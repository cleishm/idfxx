# idfxx_https_server

Type-safe HTTPS server for ESP32 with TLS support.

## Features

- `ssl_server` class extending `server` with TLS encryption
- All routing, session, and WebSocket APIs inherited from `server`, with no limit on the number of
  routes
- Type-level distinction: require HTTPS with `ssl_server&`, accept both with `server&`
- RAII lifecycle management (start/stop) with TLS encryption
- Server certificate and private key configuration (PEM format)
- Optional client certificate verification (mutual TLS)
- TLS session tickets and ECDSA peripheral support
- Chrono-typed timeouts and keep-alive intervals
- Dual API: exception-based and result-based error handling

## Requirements

- ESP-IDF 5.5 or later
- C++23 compiler

## Installation

### ESP-IDF Component Manager

Add to your project's `idf_component.yml`:

```yaml
dependencies:
  idfxx_https_server:
    version: "^5.0.0"
```

Or add `idfxx_https_server` to the `REQUIRES` list in your component's `CMakeLists.txt`.

## Usage

### Simple HTTPS Server

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled:

```cpp
#include <idfxx/http/ssl_server>
#include <idfxx/log>

// PEM-encoded certificate and key (typically embedded or loaded from NVS)
extern const char server_cert_pem[];
extern const char server_key_pem[];

try {
    idfxx::http::ssl_server srv({
        .server_port = 443,
        .server_cert = server_cert_pem,
        .private_key = server_key_pem,
    });

    srv.on_get("/api/status", [](idfxx::http::request& req) -> idfxx::result<void> {
        req.set_content_type("application/json");
        req.send(R"({"status": "ok"})");
        return {};
    });

    srv.on_post("/api/data", [](idfxx::http::request& req) -> idfxx::result<void> {
        auto body = req.read_body();
        idfxx::log::info("HTTPS", "Received: {}", body);
        req.send("accepted");
        return {};
    });

    // Server runs until srv goes out of scope

} catch (const std::system_error& e) {
    idfxx::log::error("HTTPS", "Server failed: {}", e.what());
}
```

### Result-based API

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is *not* enabled, the result-based API must be used:

```cpp
#include <idfxx/http/ssl_server>
#include <idfxx/log>

extern const char server_cert_pem[];
extern const char server_key_pem[];

auto result = idfxx::http::ssl_server::make({
    .server_port = 443,
    .server_cert = server_cert_pem,
    .private_key = server_key_pem,
});
if (!result) {
    idfxx::log::error("HTTPS", "Failed to start server: {}", result.error().message());
    return;
}
auto& srv = *result;

auto r = srv.try_on_get("/api/status", [](idfxx::http::request& req) -> idfxx::result<void> {
    if (auto res = req.try_set_content_type("text/plain"); !res) return res;
    return req.try_send("hello");
});
if (!r) {
    idfxx::log::error("HTTPS", "Failed to register handler: {}", r.error().message());
}
```

### Polymorphic Usage

Since `ssl_server` inherits from `server`, generic functions accept both HTTP and HTTPS servers:

```cpp
// Accepts both HTTP and HTTPS servers
void setup_routes(idfxx::http::server& srv) {
    srv.on_get("/status", [](idfxx::http::request& req) -> idfxx::result<void> {
        req.send("ok");
        return {};
    });
}

idfxx::http::ssl_server srv({...});
setup_routes(srv);  // works because ssl_server is a server

// Require HTTPS specifically
void setup_secure_routes(idfxx::http::ssl_server& srv) { /* ... */ }
setup_secure_routes(srv);
```

## API Overview

### `ssl_server`

Inherits from `server`. All handler registration, WebSocket, session management, and error code APIs
are provided by the base class. See the
[idfxx_http_server](../../protocols/idfxx_http_server/README.md) documentation.

**Construction:**
- `ssl_server(cfg)` - Create HTTPS server (exception-based, if enabled)
- `ssl_server::make(cfg)` - Create HTTPS server (result-based)

### `ssl_server::config`

TLS-specific configuration fields:
- `server_cert` - Server certificate in PEM format
- `private_key` - Server private key in PEM format
- `client_ca_cert` - CA certificate for client verification (mutual TLS)
- `use_ecdsa_peripheral` - Use ECDSA peripheral for key operations
- `session_tickets` - Enable TLS session tickets
- `handshake_timeout` - TLS handshake timeout (`std::nullopt` to let the driver choose). A value of
  zero or less is rejected with `invalid_arg`

Plus `bind_to_device` (ESP-IDF 6.1+), which accepts connections on one network interface only, as
for `server::config`.

Plus all standard HTTP server fields, such as task priority, ports, limits and timeouts, with
HTTPS-appropriate defaults (10KB stack, port 443, LRU purge enabled, 4 max sockets).
`max_ws_routes` (CONFIG_HTTPD_WS_SUPPORT) is one of these fields. It sets the number of WebSocket
route slots.

### Request and Response

See the [idfxx_http_server](../../protocols/idfxx_http_server/README.md) documentation for the full
request/response API.

## Error Handling

- **Error codes**: Uses `server::errc` error codes (from `idfxx::http::server`)
  - `handlers_full` - All WebSocket route slots are in use (see `config::max_ws_routes`)
- **Dual API Pattern**: `ssl_server::make` returns `idfxx::result<ssl_server>`. `ssl_server(cfg)`
  throws `std::system_error` and requires `CONFIG_COMPILER_CXX_EXCEPTIONS`

## Important Notes

- **Type distinction**: `ssl_server` inherits from `server`. Functions taking `server&` accept
  both, while `ssl_server&` enforces HTTPS at the type level
- **Certificate lifetime**: Certificate and key PEM strings are copied by ESP-IDF during server
  startup. They do not need to outlive the creation call
- **Handler lifetime**: Handlers are stored internally and must not reference stack-local data that
  goes out of scope
- **Stopping the server**: Destroying a server, or move-assigning over one that is running, stops
  it and waits for running handlers and session callbacks to return. Never do either from within
  one of that server's own handlers or callbacks: the server cannot stop until they return, so it
  deadlocks. If the server cannot be stopped (for example while the network stack is out of
  buffers), it retries briefly and then aborts, since releasing what the server is still using
  would be unsafe
- **Request lifetime**: The `request` object is only valid during the handler invocation. Do not
  store references to it
- **Thread safety**: Registering and unregistering routes and error handlers is safe from
  any task. From a task other than the server task, the call waits until the server task has made
  the change. The server task does this between requests. As a result, the caller must not hold a
  lock or other resource that a running handler waits for. Otherwise the two tasks deadlock
- **WebSocket route slots**: The number of routes has no limit. Each WebSocket route uses one slot.
  `config::max_ws_routes` sets the number of slots (default 8). When all slots are in use,
  `on_ws()` fails with `handlers_full`. Unregistering a WebSocket route frees its slot. A
  WebSocket route is a route for GET requests
- **ESP-IDF handle**: Register routes and error handlers through the server, not directly with
  ESP-IDF through `server::idf_handle()`. The server answers every request itself, including a
  request that no route matches. As a result, `httpd_register_uri_handler()` fails with
  `ESP_ERR_HTTPD_HANDLER_EXISTS`. ESP-IDF does not call an error handler that is registered with
  `httpd_register_err_handler()` for a 404 or 405 error
- **Default differences from HTTP**: Stack size is 10KB (vs 4KB). Max sockets is 4 (vs 7). LRU purge
  is enabled by default. The default port is 443

## License

Apache License 2.0 - see [LICENSE](LICENSE) for details.

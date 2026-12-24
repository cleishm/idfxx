# idfxx_http_client

Type-safe HTTP/HTTPS client for ESP32.

## Features

- Blocking `perform()` for simple request/response workflows
- Streaming `open()`/`write()`/`read()`/`close()` for large payloads
- Chunked request bodies via `open_chunked()` for uploads of unknown length
- Models `idfxx::byte_source`, so a response body can be passed to any code that consumes a byte
  stream
- TLS support with certificate pinning and bundle verification
- HTTP Basic and Digest authentication
- Automatic and manual redirect handling
- TCP keep-alive configuration
- Event callbacks for headers, data, and connection lifecycle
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
  cleishm/idfxx_http_client:
    version: "^4.0.0"
```

Or add `idfxx_http_client` to the `REQUIRES` list in your component's `CMakeLists.txt`.

## Usage

### Simple GET Request

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled:

```cpp
#include <idfxx/http/client>
#include <idfxx/log>

try {
    idfxx::http::client c({
        .url = "https://httpbin.org/get",
        .crt_bundle_attach = esp_crt_bundle_attach,
    });

    c.perform();
    idfxx::log::info("HTTP", "Status: {}", c.status_code());

} catch (const std::system_error& e) {
    idfxx::log::error("HTTP", "Request failed: {}", e.what());
}
```

### POST with Event Callback

```cpp
#include <idfxx/http/client>
#include <idfxx/log>

std::string response;

try {
    idfxx::http::client c({
        .url = "https://httpbin.org/post",
        .method = idfxx::http::method::post,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .on_event = [&](const idfxx::http::event_data& evt) {
            if (evt.id == idfxx::http::event_id::on_data) {
                response.append(reinterpret_cast<const char*>(evt.data.data()),
                                evt.data.size());
            }
        },
    });

    c.set_header("Content-Type", "application/json");
    c.set_post_field(R"({"key": "value"})");
    c.perform();

    idfxx::log::info("HTTP", "Status: {}, Body: {}", c.status_code(), response);

} catch (const std::system_error& e) {
    idfxx::log::error("HTTP", "Request failed: {}", e.what());
}
```

### Streaming API

```cpp
#include <idfxx/http/client>
#include <idfxx/log>

try {
    idfxx::http::client c({
        .url = "https://httpbin.org/get",
        .crt_bundle_attach = esp_crt_bundle_attach,
    });

    c.open();
    auto content_length = c.fetch_headers();
    idfxx::log::info("HTTP", "Content-Length: {}", content_length);

    std::array<std::byte, 256> buf;
    size_t total = 0;
    while (true) {
        size_t n = c.read(buf);
        if (n == 0) break;
        total += n;
    }
    idfxx::log::info("HTTP", "Read {} bytes", total);
    c.close();

} catch (const std::system_error& e) {
    idfxx::log::error("HTTP", "Request failed: {}", e.what());
}
```

### Chunked Upload

When the request body's length isn't known up front, `open_chunked()` sends it with chunked transfer
encoding. Each `write()` sends one chunk. `finish()` ends the body.

```cpp
#include <idfxx/http/client>
#include <idfxx/log>

try {
    idfxx::http::client c({
        .url = "https://httpbin.org/post",
        .method = idfxx::http::method::post,
        .crt_bundle_attach = esp_crt_bundle_attach,
    });

    auto writer = c.open_chunked();
    writer.write("first part,");
    writer.write("second part");
    writer.finish();

    c.fetch_headers();
    idfxx::log::info("HTTP", "Status: {}", c.status_code());
    c.close();

} catch (const std::system_error& e) {
    idfxx::log::error("HTTP", "Upload failed: {}", e.what());
}
```

### Result-based API

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is *not* enabled, the result-based API must be used:

```cpp
#include <idfxx/http/client>
#include <idfxx/log>

auto result = idfxx::http::client::make({
    .url = "https://httpbin.org/get",
    .crt_bundle_attach = esp_crt_bundle_attach,
});
if (!result) {
    idfxx::log::error("HTTP", "Failed to create client: {}", result.error().message());
    return;
}
auto& c = **result;

if (auto r = c.try_perform(); !r) {
    idfxx::log::error("HTTP", "Request failed: {}", r.error().message());
    return;
}

idfxx::log::info("HTTP", "Status: {}", c.status_code());
```

## API Overview

### Types

- `method` - HTTP request methods (GET, POST, PUT, DELETE, etc.)
- `auth_type` - Authentication types (none, basic, digest)
- `transport` - Transport types (unknown, tcp, ssl)
- `event_id` - Event identifiers for callbacks
- `event_data` - Data passed to event callbacks
- `client` - HTTP client session
- `client::chunk_writer` - Writer for a chunked request body

### `client`

**Creation:**
- `client(cfg)` - Constructor (exception-based, if enabled)
- `make(cfg)` - Create client (result-based)

**Request Configuration:**
- `set_url(url)` / `try_set_url(url)` - Set request URL
- `set_method(m)` - Set HTTP method
- `set_header(key, value)` / `try_set_header(key, value)` - Set request header
- `delete_header(key)` - Remove request header
- `get_header(key)` - Get request header (returns `std::optional`)
- `set_post_field(data)` - Set POST body (text or bytes). Content-Type defaults to
  `application/x-www-form-urlencoded` unless set with `set_header()`
- `set_username(user)` / `try_set_username(user)` - Set auth username
- `set_password(pass)` - Set auth password
- `set_auth_type(type)` - Set auth type
- `set_timeout(dur)` - Set request timeout

**Simple Request:**
- `perform()` / `try_perform()` - Execute blocking request

**Streaming:**
- `open(write_len)` / `try_open(write_len)` - Open connection
- `open_chunked()` / `try_open_chunked()` - Open connection for a chunked request body. Returns a
  `chunk_writer`
- `write(data)` / `try_write(data)` - Write all of `data` to the request body (text or bytes)
- `fetch_headers()` / `try_fetch_headers()` - Read response headers
- `read(buf)` / `try_read(buf)` - Read response body into a byte or `char` buffer. Returns 0 at end
  of response. `try_read(idfxx::byte_span)` makes the client an `idfxx::byte_source`
- `flush_response()` / `try_flush_response()` - Discard remaining data
- `close()` / `try_close()` - Close connection

**Response:**
- `status()` - HTTP status code as an `idfxx::http::status_code`
- `status_code()` - HTTP status code as a number
- `content_length()` - Response content length
- `is_chunked_response()` - Check chunked encoding
- `get_response_header(key)` - Get response header (returns `std::optional`). Requires
  `CONFIG_ESP_HTTP_CLIENT_SAVE_RESPONSE_HEADERS` (ESP-IDF 6.0+)
- `get_url()` - Get current effective URL, without the query string

**Redirect:**
- `set_redirection()` / `try_set_redirection()` - Apply redirect URL
- `reset_redirect_counter()` - Reset redirect counter

### `client::chunk_writer`

- `write(data)` / `try_write(data)` - Send text or bytes as one chunk. Empty data sends nothing
- `finish()` / `try_finish()` - Send the terminating chunk, completing the request body

## Error Handling

- **HTTP-specific errors**: `client::errc` enum maps to ESP-IDF `ESP_ERR_HTTP_*` codes
  - `max_redirect` - Too many redirects
  - `connect` - Connection failed
  - `write_data` - Write error
  - `fetch_header` - Header read error
  - `invalid_transport` - Bad transport type
  - `connecting` - Connection in progress (async)
  - `eagain` - Timed out: `read()` before any data arrived, `write()` while waiting to send, or
    `fetch_headers()` / `perform()` before the response headers arrived
  - `connection_closed` - `read()` found the connection closed (or failed) before the response body
    was complete
  - `not_modified` - Server responded 304 Not Modified
  - `range_not_satisfiable` - Server responded 416 Range Not Satisfiable
  - `read_timeout` - Timed out reading response data (ESP-IDF 5.5.2+). ESP-IDF 5.5.2 through 6.1
    report a `perform()` body-read timeout as `incomplete_data` instead
  - `incomplete_data` - Response body ended before the full Content-Length or final chunk.
    `perform()` returns this error when the body read times out or the server closes the connection
    early (ESP-IDF 5.5.2+). Earlier versions complete `perform()` successfully with the truncated
    body
  - `redirect_downgrade` - Redirect from HTTPS to a non-HTTPS URL was blocked (ESP-IDF 6.0+)
  - `header_too_long` - A request header does not fit in the transmit buffer (ESP-IDF 6.0+)
- **Configuration errors**: creating a client fails with `idfxx::errc::invalid_arg` when an optional
  `config` setting is given an out-of-range value: a `port` of 0, a `timeout`, buffer size, redirect
  count or keep-alive time of 0 or less, a `keep_alive_count` of 0, an empty `path`, or a negative
  `max_authorization_retries`
- **Server address errors**: creating a client fails with `idfxx::errc::invalid_arg` when the `url`
  is malformed, or when the config has neither a `url` nor both a `host` and a `path`. `set_url()`
  fails with the same error for a malformed URL
- **Invalid request text**: `set_header()` fails with `idfxx::errc::invalid_arg` for a header name
  that is not valid. A carriage return, line feed or null character in a header value, a URL, a
  username or the `host`, `path`, `query` or `user_agent` setting also fails with
  `idfxx::errc::invalid_arg`. As a result, untrusted text cannot add headers to the request
- **Dual API Pattern**: `try_*` methods return `idfxx::result<T>`. Throwing methods raise
  `std::system_error` and require `CONFIG_COMPILER_CXX_EXCEPTIONS`

## Important Notes

- **Not thread-safe**: The client handle is not thread-safe. Callers must synchronize access
- **Driver defaults**: Optional `config` settings left unset (`port`, `timeout`,
  `user_agent`, buffer sizes, redirect and authorization retry limits, keep-alive tuning) are chosen
  by the driver. Set `max_authorization_retries` to 0 to disable authorization retries. To stop
  following redirects, set `disable_auto_redirect`. The client then returns the 3xx response instead
  of failing
- **Keep-alive limit**: The keep-alive idle time plus the count times the interval is limited to
  `UINT32_MAX` milliseconds (about 49.7 days). A longer combination is shortened. The idle time is
  kept. The count is reduced first, then the interval. For a setting that is `std::nullopt`, the
  combination uses the driver's value, which can also be reduced
- **Certificate lifetime**: TLS certificate strings are copied internally, and the copies are kept
  for the client's lifetime
- **POST field ownership**: `set_post_field()` copies the data internally since ESP-IDF stores only
  a pointer
- **POST field content type**: `set_post_field()` sends `Content-Type:
  application/x-www-form-urlencoded` unless a Content-Type has been set with `set_header()`. Set the
  header for any other kind of body (JSON, binary data)
- **Event callbacks**: The `on_event` callback runs in the context of the HTTP task. Keep handlers
  brief
- **Exceptions in callbacks**: With exceptions enabled, an exception thrown by `on_event` is logged
  and otherwise ignored, and the request continues. An exception thrown by `crt_bundle_attach` is
  logged and treated as returning a non-zero error code
- **Streaming workflow**: Call `open()` → optional `write()` → `fetch_headers()` → `read()` in a
  loop → `close()`
- **Chunked upload workflow**: Call `open_chunked()` → `write()` on the returned writer → `finish()`
  → `fetch_headers()`. Fetching headers before `finish()` is a usage error. The writer refers to its
  client, which must outlive it and must not be moved while it exists
- **Chunked write failures**: A `write()` or `finish()` that times out fails with `eagain`. Any
  other send failure is `write_data`. Either way, part of the chunk may already have been sent, so
  the writer sends nothing more, and later calls fail with `invalid_state`
- **Abandoned chunked requests**: Destroying a writer before `finish()` completes (including after a
  failure) abandons the request. Nothing more is sent, so the body stays unterminated. A warning is
  logged. The client then fails `fetch_headers()`, `read()`, `flush_response()` and `write()` with
  `invalid_state` instead of blocking on or corrupting that connection. The next `open()`,
  `open_chunked()` or `perform()` closes the connection, logs a warning, and starts on a new
  connection. `close()` and `cancel_request()` also end the abandoned request

## License

Apache License 2.0 - see [LICENSE](LICENSE) for details.

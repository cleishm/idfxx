# Changelog

All notable changes to **idfxx** are documented in this file.

The repository follows [calendar versioning](https://calver.org/); individual components follow
[semantic versioning](https://semver.org/) independently. A component's version only bumps when that
component changes.

## Unreleased

### New components

- `idfxx_mdns` `1.0.0` — advertises the device's hostname and its DNS-SD services, with TXT records,
  subtypes and delegated hosts. It runs one-shot PTR, SRV, TXT, A and AAAA queries, which block or
  return a future. A browser follows the instances of a service type. Local lookups return the
  services that the device advertises.

## v2026.12.06

A new component, idfxx_persistent_log, keeps log lines and faults in flash across resets. idfxx_log
adds log sinks. idfxx_task 3.0.0 checks task configs and adds result-based task creation. The
documentation of every component is rewritten in plain language, and docs that stated the wrong
behavior are corrected. Only components that changed since v2026.11.18 are listed, each with its
new version. Each listed component requires its idfxx dependencies at the versions in this release
or later.

### Upgrading

These changes need attention when upgrading:

- **idfxx_task 3.0.0.** Without `CONFIG_COMPILER_CXX_EXCEPTIONS`, the `task` constructor,
  `task::spawn()` and `task::self::set_priority()` are not available. Use `task::make()`,
  `task::try_spawn()` and `self::try_set_priority()`. A task config value that is out of range
  fails with `idfxx::errc::invalid_arg`.
- **idfxx_wifi 4.1.0.** `connect(timeout)` and `connect_sta` no longer fail at the first
  disconnect. They connect again until the timeout elapses. Code that retries after a failed
  connect can pass its whole time limit as the timeout instead.

See [UPGRADING.md](UPGRADING.md#v20261206) for the steps that idfxx_task 3.0.0 needs.

### New components

- `idfxx_persistent_log` `0.1.0` — a new component that keeps a log in flash across resets and
  power cuts. By default, it stores ESP-IDF's warnings and errors. The app adds its own lines. It
  also stores the faults that the app records, and a reset that a fault causes. Each fault keeps a
  copy of the log lines that led up to it. Lines go first to RTC memory, and then to a flash
  partition or to a `sector_store` that the app implements. The app reads the log and the faults
  as entries or as text.

### Breaking changes

- `idfxx_task` `3.0.0` — creating a task with an out-of-range priority, a stack size below
  `configMINIMAL_STACK_SIZE` or a core that FreeRTOS does not run on fails with `invalid_arg`.
  Before, FreeRTOS stopped the program with an assert for an out-of-range priority or core, and it
  set up a stack that was too small. `task::make()` and `task::try_spawn()` create tasks and return
  a result. The constructor, `spawn()` and `self::set_priority()` are available only with
  `CONFIG_COMPILER_CXX_EXCEPTIONS`, and they throw `std::system_error`. `try_set_priority()` and
  the new `self::try_set_priority()` check the priority range.

### Enhancements

- `idfxx_log` `1.1.0` — adds log sinks. A sink receives the log lines that it wants. The lines that
  it receives do not depend on the console's log levels. `add_sink(s)` adds a sink for the lines
  logged through `idfxx::log`. With `CONFIG_IDFXX_LOG_ALL_LINES` enabled, `add_sink(all_lines, s)`
  adds a sink for every ESP-IDF log line. `remove_sink(s)` returns once no call into the sink is in
  progress. The formatting functions also format a line that is more verbose than the console's
  level, if a sink wants it. Without `CONFIG_IDFXX_STD_FORMAT`, the component compiles no sources.
  As a result, an app can disable `std::format` while a component that it uses depends on
  idfxx_log.
- `idfxx_nvs` `2.1.0` — adds `find_value<T>`, `find_string`, `find_blob` and `find_blob<T>`, with
  `try_*` forms. They return an empty `std::optional` when the key is not found or holds a value of
  another type. They throw or return any other error. A read, `blob_size` or erase with a key
  longer than 15 characters fails with `nvs::errc::key_too_long`. Before, the operation used the
  entry whose key is the first 15 characters of the key.
- `idfxx_wifi` `4.1.0` — `connect(timeout)` and `connect_sta` connect again each time the station
  is disconnected before it gets an address, until the timeout elapses. Before, they failed at the
  first disconnect. At the timeout, they stop the attempt in progress, log the last disconnect
  reason and fail with `wifi::errc::timeout`. If the station already has an address, they return
  it. A `disconnect()`, a `stop()`, or a `set_roles()` without the station role from another task
  ends the wait with `wifi::errc::not_connect`, `wifi::errc::not_started` or `wifi::errc::mode`.
- `idfxx_epaper` `2.1.0`, `idfxx_epaper_el133uf1` `2.1.0` — adds the protected
  `do_has_shadow_frame()` hook. A driver that keeps a shadow frame, which is a copy of the frame in
  host memory, returns `true` from it. On such a panel, `write` and `clear` do not wait for an
  update in progress. As a result, the app can write the next frame while the panel refreshes. The
  new protected `is_busy()` reads the BUSY line once without waiting. The EL133UF1 driver keeps a
  shadow frame. When the update has finished, the next write or clear turns the panel's drive rails
  off.
- `idfxx_http_server` `3.1.0` — `request::set_status`, `send_error` and `try_send_error` take a
  `status_code`. The `int` forms behave the same way. `set_status` sends the reason phrase of every
  listed status code. For any other value, it sends the number followed by a space. Before, it sent
  a reason phrase for 15 codes only. `request::path()` returns the path of the request URI, without
  the query string. `request::wildcard()` returns the part of the path that the trailing `*` of a
  wildcard route matched. The `error_pages` example reads the item name with `wildcard()`.
  `send_error` and `try_send_error` with a code that has no default error response and an empty
  message no longer crash. They fail with `invalid_arg` for a code outside 100 to 999, and for a
  1xx code, 204 or 304, whose response must not have a body. `set_status` requires a code in 100 to
  999. Handler registration and unregistration can be called from any task. After
  `unregister_handler` returns, the server does not call the handler of the route. A frame on an
  open session of a WebSocket route closes that session. Before, the session used the freed
  handler. A handler that unregisters its own route stays valid until it returns. An error handler
  that unregisters or replaces the handler for its own status stays valid until it returns.
  Before, it was destroyed while it ran. A server can be moved while it handles requests. Before,
  a move raced with the server task. The session callbacks also run for a session that opens while
  the server starts. `idfxx_http_server` requires `idfxx_core` `^1.4.0`.
- `idfxx_core` `1.4.0` — `<idfxx/hex>` parses hexadecimal text with `parse_hex` and
  `try_parse_hex`. The bytes go into the caller's buffer or into a `std::array`. The text can
  have a separator between bytes.
- `idfxx_epaper_el133uf1` `2.1.0` — supports `refresh_mode::fast`. A fast refresh runs the full
  waveform on a faster frame clock. It takes from about 18 s down to 11 s, compared with 25-30 s for
  a full refresh. It runs at one of four `fast_quality` levels. The new
  `config::fast_refresh_quality` sets the level, and `refresh(fast_quality)` sets it for one
  refresh.
- `idfxx_netif` `2.2.0` — deprecates `dhcp_option_id`, which nothing in idfxx uses. Set DHCP server
  options with `dhcp_server_config`.
- `idfxx_epaper_image` `1.2.0` — requires epaper-image `^0.7.0`, which corrects the tint that the
  EL133UF1 shows in mixed colors. On the EL133UF1, mixed colors lose a yellow cast, most visibly
  blues, greens, skies and skin. Grays and the most saturated reds and magentas do not change. The
  EL133UF1's `calibration::id()` changes, so frames stored for it are no longer current. Its
  conversion of most photographs takes 1.2 to 1.3 times as long, and of very saturated ones up to
  1.76 times. Firmware that uses the EL133UF1 calibration takes 22.5 KB more flash. The new
  `write_options::color_correction` turns the correction off, which gives the earlier output and
  speed. The GDEY075T7 calibrations do not change. Projects that use epaper-image directly raise
  their constraint to `^0.7.0`. Code that fills every member of `epi_colour_panel_config_t` or
  `epi_config_t` by name, such as for `calibration::make`, sets the new `cast_field` and
  `skip_colour_correction` members, or `-Wmissing-field-initializers` reports them.

### Fixes

- `idfxx_radio_sx126x` `3.0.1` — `sx126x::make` fails with `invalid_arg` when `worker_priority`,
  `worker_stack_size` or `worker_core` is out of range. Before, it created the worker task with the
  value unchanged. The `dio1_mask` docs list `header_err`, which the default mask includes. The
  docs say that a packet that crosses the end of the receive buffer in continuous mode reads back
  intact.
- `idfxx_spi` `3.0.1` — destroying or move-assigning over a `master_device` while the calling
  thread holds its lock releases the lock first. Before, the device stayed registered, and the bus
  could not be freed.
- `idfxx_gpio` `1.1.2` — `isr_handler_remove` and `try_isr_handler_remove` fail with `not_found`
  for a handler that an earlier remove or `isr_handler_remove_all` already removed. Before, they
  reported success.
- `idfxx_pwm` `3.1.1` — `set_duty`, `fade_to` and the `start` overloads that take an
  `output_config`, and their `try_*` forms, fail with `invalid_arg` for a NaN duty. Before, a NaN
  duty caused undefined behavior.
- `idfxx_https_server` `4.0.1` — requires `idfxx_http_server` `3.1.0`, so an `ssl_server` gets the
  `idfxx_http_server` `3.1.0` fixes. The `wildcard_uri_match` docs match those of `server::config`.
- `idfxx_gfx` `3.0.1`, `idfxx_lcd_ili9341` `4.0.1` — the ILI9341 examples mirror the image
  horizontally in portrait, as most ILI9341 modules need. The orientation table in the
  `idfxx_lcd_ili9341` README gives the `swap_xy()` and `mirror()` settings that these modules need
  for each orientation.
- `idfxx_lcd_touch_stmpe610` `4.0.1` — the `touch_paint` example mirrors the panel and the touch
  X axis in portrait. The Touch Orientation section of the README gives touch settings that match
  the `idfxx_lcd_ili9341` orientation table.
- `idfxx_wifi` `4.1.0`, `idfxx_net` `3.0.1`, `idfxx_netif` `2.2.0`, `idfxx_http_client` `3.0.1`,
  `idfxx_http_server` `3.1.0`, `idfxx_https_server` `4.0.1`, `idfxx_crypto` `1.0.1` — the Wi-Fi
  examples initialize NVS before `wifi::init()`. Without NVS, `wifi::init()` failed. The examples
  with listeners on the system event loop set `CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE` to 4096.
  Their listeners format log messages and overflowed the default stack. The `idfxx_wifi` docs say
  that `init()` needs NVS.
- `idfxx_event` `1.0.4` — the docs say that listeners on the system event loop run on the system
  event task, and that its default stack is too small for listeners that format log messages. The
  `event_loop_demo` example sets the stack to 4096.
- `idfxx_epaper_ssd1680` `3.0.1`, `idfxx_epaper_el133uf1` `2.1.0`, `idfxx_epaper_uc8179` `3.0.1` —
  the sources carry the MIT license notices of the Seeed_GFX2 and Adafruit_EPD code that their
  waveform tables and register sequences come from.
- `idfxx_sdcard` `1.0.1` — `card::make` over SPI checks that the bus has DMA before it adds the
  card's device to the bus. A bus without DMA no longer has a device added and removed again.
- `idfxx_epaper` `2.1.0`, `idfxx_jpeg` `1.0.2`, `idfxx_fatfs` `1.0.1`, `idfxx_net` `3.0.1` —
  require idfxx_core `^1.4.0`. This change does not affect their API or behavior.
- `idfxx_hw_support` `1.2.1`, `idfxx_epaper_ssd1680` `3.0.1`, `idfxx_epaper_uc8179` `3.0.1`,
  `idfxx_wifi` `4.1.0`, `idfxx_http_server` `3.1.0`, `idfxx_fatfs` `1.0.1`, `idfxx_nvs` `2.1.0`,
  `idfxx_crypto` `1.0.1` — error messages, log lines, example output and compile-time error text
  say "Wi-Fi", "ePaper" and "tag size". The idfxx_nvs log lines name the secure init functions
  that they follow. The error messages of idfxx_nvs, idfxx_crypto and idfxx_http_server say what
  their error codes mean.
- `idfxx_crypto` `1.0.1` — the `webhook_verify` example sets the main task stack to 4096 bytes.
- `idfxx_adc` `2.1.1`, `idfxx_button` `2.0.2`, `idfxx_console` `2.0.2`, `idfxx_dht` `2.1.1`,
  `idfxx_ds18x20` `4.0.1`, `idfxx_event_group` `1.0.4`, `idfxx_font` `1.1.1`, `idfxx_font_inter`
  `1.0.1`, `idfxx_font_spleen` `1.0.3`, `idfxx_http` `1.0.4`, `idfxx_i2c` `3.0.1`, `idfxx_image`
  `1.0.2`, `idfxx_lcd` `4.0.1`, `idfxx_lcd_image` `2.0.1`, `idfxx_lcd_ssd1306` `3.0.1`,
  `idfxx_lcd_touch` `3.0.2`, `idfxx_onewire` `2.0.1`, `idfxx_ota` `2.0.1`, `idfxx_panel_io`
  `3.0.1`, `idfxx_partition` `2.0.1`, `idfxx_queue` `1.0.4`, `idfxx_radio` `3.0.1`,
  `idfxx_rotary_encoder` `2.0.2`, `idfxx_rtc` `1.0.1`, `idfxx_rtc_pcf8563` `1.0.1`, `idfxx_sleep`
  `1.1.2`, `idfxx_spi` `3.0.1`, `idfxx_timer` `1.1.2` — documentation fixes. The idfxx_lcd_ssd1306
  and idfxx_rotary_encoder docs say that use of a moved-from object is undefined behavior. The
  idfxx_queue docs say that `overwrite` needs a queue of length 1. The idfxx_i2c docs say that
  destroying a bus while a thread holds its lock is undefined behavior. The idfxx_event_group and
  idfxx_queue examples require idfxx_task `^3.0.0`.

## v2026.11.18

Six new components add SD and MMC card access, FAT filesystems on cards and flash, message digests
and MACs, a real-time clock interface with a PCF8563 driver, and the Inter typeface. idfxx_gfx draws
proportional UTF-8 text with line wrapping, rounded rectangles, ellipses, circles, triangles and
1-bit bitmaps. Byte buffers across the library move to `idfxx::byte_view` and `idfxx::byte_span`,
and 24 components take major versions, most for the byte-buffer change or the new I2C, SPI and
panel I/O majors; changes shared across components are summarized under Upgrading. Components
move into area directories. Only components that changed since v2026.11.08 are listed, each with
its new version.

### Upgrading

These changes need attention when upgrading:

- **Byte buffers.** Bytes passed in are `idfxx::byte_view`, and buffers the API fills are
  `idfxx::byte_span`. Both accept `std::byte` and `uint8_t` containers and `{ptr, len}`, so most
  calls compile unchanged. Pointer-and-length overloads are removed: pass `{ptr, len}`, which takes
  `void`, `std::byte` and `uint8_t` pointers; view other objects with `std::as_bytes`. Opaque data
  handed back, such as blobs, payloads and digests, is `std::byte`; use `std::to_integer` where you
  need a number.
- **Bus majors.** idfxx_i2c, idfxx_spi and idfxx_panel_io are now `3.0.0`, and the LCD, touch,
  ePaper and SX126x drivers built on them require the new versions; idfxx_nvs and idfxx_ota
  likewise require idfxx_partition `^2.0.0`. Raise their constraints together.
- **WiFi `connect_sta` is station-only.** `connect_sta()` makes the station the only role, stopping
  a running AP. For AP+STA, set the roles and configs, call `start()`, then the new
  `connect(timeout)`.
- **quanta 0.2.** Components that use quanta require `cleishm/quanta` `^0.2.0`. Projects that
  depend on quanta directly raise their constraint to match; quanta 0.2 adds the `quanta::data`
  domain and keeps existing code compatible.

See [UPGRADING.md](UPGRADING.md#v20261118) for the steps each component needs.

### New components

- `idfxx_sdcard` `1.0.0` — SD and MMC/eMMC cards over SPI (any target) or SDMMC (esp32, esp32s3,
  esp32p4), with card identification and capacity, card-detect and write-protect pins, SDMMC speed
  modes, and raw sector read, write, erase and discard
- `idfxx_fatfs` `1.0.0` — FAT filesystems on SD cards or wear-leveled flash partitions, used through
  standard C and C++ file I/O, plus read-only prebuilt images; optional formatting, free-space
  queries and reset-safe `replace_file()` / `recover_file()`
- `idfxx_crypto` `1.0.0` — message digests (SHA-1, SHA-2, SHA-3, MD5) and MACs (HMAC and AES-CMAC),
  one type per algorithm, with one-shot and incremental APIs and constant-time verification;
  hardware SHA and AES are used where the chip has them
- `idfxx_rtc` `1.0.0` — abstract `idfxx::rtc::clock` interface for battery-backed RTC chips, in UTC
  `sys_seconds`; `now()` returns `std::nullopt` until the chip holds a trustworthy time
- `idfxx_rtc_pcf8563` `1.0.0` — NXP PCF8563 RTC driver with alarm, countdown timer, CLKOUT and
  oscillator-stop detection, and `sync_time` and `alarm_wake` examples
- `idfxx_font_inter` `1.0.0` — the Inter typeface (SIL OFL 1.1), Regular and Medium, as 16, 24, 32
  and 48 px proportional fonts with Windows-1252 coverage; unused sizes drop at link time

### Breaking changes

- `idfxx_i2c` `3.0.0` — register addresses are one byte by default, set per device with
  `register_address`. `read_register` uses a repeated START, and the fixed register delays are
  gone. Asynchronous transfers are removed. Failed transfers report `errc::invalid_response` or the
  driver's error, and the bus-lock wait is bounded by the timeout. `receive(size)` and
  `read_register(reg, size)` no longer return vectors. Adds single-byte and byte-ordered register
  values, braced-list `transmit` and `write_register`, `scl_speed()` and timed bus locking
- `idfxx_spi` `3.0.0` — `transaction::length` and `rx_length` are optional and derived from the
  buffers when unset. `use_txdata` / `use_rxdata` and the vector-returning `receive(size)` are
  removed. `max_transaction_length()` no longer reports 0 before a device is attached. On
  half-duplex devices, `receive()` and `polling_receive()` read in a MISO phase only, so they no
  longer fail with `errc::invalid_arg` on targets that can't combine MOSI and MISO phases. Adds
  `transfer` with a braced-list write
- `idfxx_panel_io` `3.0.0` — requires idfxx_spi and idfxx_i2c `^3.0.0`
- `idfxx_lcd` `4.0.0` — `draw_bitmap` takes a `byte_view` and checks its size against the region
  and the panel's pixel format (`errc::invalid_size`); invalid regions fail with
  `errc::invalid_arg`. Panel drivers pass bits per pixel to the `panel` constructor. Adds
  `axes_swapped()` and `native_bits_per_pixel()`
- `idfxx_lcd_ili9341` `4.0.0` — requires idfxx_lcd `^4.0.0` and idfxx_panel_io `^3.0.0`. In 18-bit
  color, `draw_bitmap` data must be three bytes per pixel, and RGB565 framebuffer writes fail with
  `errc::invalid_size`
- `idfxx_lcd_ssd1306` `3.0.0` — requires idfxx_lcd `^4.0.0` and idfxx_panel_io `^3.0.0`.
  `draw_bitmap` regions not aligned to 8-pixel pages fail with `errc::invalid_arg` instead of
  drawing in the wrong place, and writing a framebuffer while the axes are swapped fails with
  `errc::invalid_state`
- `idfxx_lcd_touch_stmpe610` `4.0.0` — requires idfxx_panel_io `^3.0.0`
- `idfxx_lcd_image` `2.0.0` — requires idfxx_lcd `^4.0.0`
- `idfxx_epaper_ssd1680` `3.0.0`, `idfxx_epaper_uc8179` `3.0.0` — require idfxx_panel_io `^3.0.0`
- `idfxx_epaper_el133uf1` `2.0.0` — requires idfxx_spi `^3.0.0`
- `idfxx_gfx` `3.0.0` — the `canvas(surface, x, y)` constructor is removed; pass the drawing-space
  size too. A `render_banded` canvas reports the whole frame's size in every band, so layout
  anchored to the bottom edge and rotated views land correctly. Drawing positions are signed `int`,
  so shapes and text can start off the top or left edge and draw their visible part, and canvas
  windows can start off their parent canvas. Adds proportional UTF-8 text and wrapped, aligned text
  boxes (`draw_text_box`, `text_align`), with a `proportional_text` example. Adds filled and
  outlined rounded rectangles, ellipses, circles and triangles (`fill_round_rect`, `fill_ellipse`,
  `fill_circle`, `fill_triangle` and their `draw_*` outlines), and 1-bit bitmaps (`mono_bitmap`,
  `bit_order`, `draw_bitmap`) drawn transparently or over a paper value
- `idfxx_onewire` `2.0.0` — `check_crc16` takes two `byte_view`s, and a CRC that isn't two bytes
  returns `false`. Adds `address::bytes()`, an `address` constructor from ROM bytes, `read<N>()`,
  braced-list `write`, and fill, alignment and width in the address formatter. `crc8` no longer
  truncates data over 255 bytes, and `crc16` no longer hangs on data over 65535 bytes
- `idfxx_ds18x20` `4.0.0` — requires idfxx_onewire `^2.0.0`
- `idfxx_radio` `3.0.0` — the `do_start_transmit`, `do_start_receive` and `do_read_received` hooks
  take `byte_view` / `byte_span`
- `idfxx_radio_sx126x` `3.0.0` — requires idfxx_radio and idfxx_spi `^3.0.0`. Buffer reads and
  writes over 256 bytes fail with `errc::invalid_arg`. Adds single-byte register access and
  `read_command<N>()` / `read_register<N>()`
- `idfxx_net` `3.0.0` — socket and channel buffers, `recv` results and `datagram::data` are
  `byte_view` / `byte_span`, so `uint8_t` buffers work directly. The undocumented
  `errno_to_error_code`, `lwip_err_to_error_code` and `gai_to_error_code` helpers are no longer
  declared in `<idfxx/net/error>`
- `idfxx_wifi` `4.0.0` — `connect_sta()` is station-only; adds `connect(timeout)`. `set_vendor_ie`
  takes the whole element as a `byte_view` and validates it, and `vendor_ie_cb` receives the element
  as a `byte_view`. Full-length station SSIDs and 64-digit hex PSKs are accepted, and reading back
  configs and scan records no longer runs past fixed-size fields; an AP SSID stored NUL-terminated
  reads back instead of as empty. The netifs from `make_sta_netif()`
  and `make_ap_netif()` are released fully, fixing a leak and a crash when WiFi restarts with a role
  whose netif was destroyed
- `idfxx_http_client` `3.0.0` — `write` returns nothing, and a partial write fails with
  `client::errc::write_data` instead of returning a short count. `event_data::data` is a
  `byte_view`. Adds `set_post_field(byte_view)`; `set_post_field` sets a form Content-Type when none
  is set, so it no longer fails on ESP-IDF 6
- `idfxx_http_server` `3.0.0` — `recv*` are renamed `read`, `try_read` and `read_body`, and a body
  cut short fails with `errc::invalid_request`; `request` is a byte source. The string response
  setters throw, with `try_set_status`, `try_set_content_type` and `try_set_header` for result-based
  code; header text is validated, and exceeding `max_resp_headers` is an error. An empty
  `send_chunk` no longer ends the response; adds `send_chunk(byte_view)`. WebSocket frame data is
  `std::byte`. Adding a response header no longer corrupts earlier ones. Destroying a server, or
  move-assigning over a running one, waits for in-flight handlers and callbacks instead of freeing
  their state while they run, and aborts if the server can't be stopped
- `idfxx_https_server` `4.0.0` — requires idfxx_http_server `^3.0.0`, whose request and teardown
  changes apply to its servers and handlers
- `idfxx_nvs` `2.0.0` — requires idfxx_partition `^2.0.0`. Blobs are written from a `byte_view` or
  any trivially copyable value, and `get_blob` returns `std::vector<std::byte>`; the
  pointer-and-length `set_blob` is removed. Adds `get_blob(key, buf)`, `get_blob<T>` and
  `blob_size`. `secure_config` keys are `std::byte` arrays
- `idfxx_ota` `2.0.0` — requires idfxx_partition `^2.0.0`. `update::write` and `write_with_offset`
  take a `byte_view`, replacing the pointer-and-length overloads, and `app_elf_sha256()` returns
  `std::array<std::byte, 32>`
- `idfxx_partition` `2.0.0` — `read`, `write`, `read_raw` and `write_raw` take `byte_span` /
  `byte_view`, replacing the pointer-and-length overloads, and `sha256()` returns
  `std::array<std::byte, 32>`. Adds `mmap_handle::bytes()`

### Enhancements

- `idfxx_core` `1.3.0` — adds `byte_view` and `byte_span`, `idfxx::hex` for formatting bytes,
  `utf8_view`, `chrono::set_system_time` and `app::elf_sha256()`. Byte sources read through a
  `byte_span`. A `file_source` read error with no errno reports `EIO` instead of `errc::fail`
- `idfxx_font` `1.1.0` — adds proportional fonts with UTF-8 text metrics and ink extents, line
  breaking (`break_lines`), the ink bounds of a line of text (`text_ink_bounds`, `ink_bounds`), and
  `ttf_to_c.py` with the `idfxx_font_generate()` CMake function for generating fonts from TrueType
  and OpenType faces, with the face's own hinting or FreeType's auto-hinter. Requires idfxx_core
  `^1.3.0`
- `idfxx_netif` `2.1.0` — adds `interface::take(handle, destroy_fn)` to release a handle with a
  given function, and `dhcp_server_start(dhcp_server_config)` to set the DHCP server's lease time,
  lease range, router and DNS offers and captive-portal URI before starting it.
  `sntp::sync_wait` rounds sub-millisecond timeouts up instead of down. The DHCP server API is left
  out when `CONFIG_LWIP_DHCPS` is disabled, which previously failed to link
- `idfxx_adc` `2.1.0` — adds `input::read_pin_voltage()` for the calibrated voltage at the pin, not
  scaled by the divider, and `divider_ratio::source_voltage()` to convert a pin voltage to the
  source voltage
- `idfxx_hw_support` `1.2.0` — the `mac_address` formatter accepts fill, alignment and width
- `idfxx_dht` `2.1.0`, `idfxx_pwm` `3.1.0` — require quanta `^0.2.0`
- `idfxx_epaper_image` `1.1.0` — adds `calibration::id()` and `renderer::version::current()`, which
  together tell whether the conversion a stored frame was made with is unchanged. Requires
  epaper-image `^0.6.0`; panel output is unchanged. Projects that use epaper-image directly raise
  their constraint to match: since 0.5.0 its resampler config takes the source rectangle as an
  `epi_rect_t`, and `epi_layout_cover` / `epi_layout_fit` take a region. Documentation fixes

### Fixes

- `idfxx_epaper` `2.0.1`, `idfxx_jpeg` `1.0.1` — accept byte sources whose `try_read` takes
  `std::span<std::byte>` or `idfxx::byte_span`; require idfxx_core `^1.3.0`
- `idfxx_gpio` `1.1.1` — `deep_sleep_hold_enable()` and `deep_sleep_hold_disable()` are left out on
  esp32p4, where ESP-IDF has no all-pins deep-sleep hold
- `idfxx_button` `2.0.1`, `idfxx_console` `2.0.1`, `idfxx_event` `1.0.3`, `idfxx_event_group`
  `1.0.3`, `idfxx_font_spleen` `1.0.2`, `idfxx_http` `1.0.3`, `idfxx_image` `1.0.1`,
  `idfxx_lcd_touch` `3.0.1`, `idfxx_log` `1.0.3`, `idfxx_queue` `1.0.3`, `idfxx_rotary_encoder`
  `2.0.1`, `idfxx_sleep` `1.1.1`, `idfxx_task` `2.0.1`, `idfxx_timer` `1.1.1` — documentation fixes
  and corrected repository links. The idfxx_console package includes its license, and idfxx_event
  documents use of a moved-from `event_loop` as undefined behavior

### Other changes

- UPGRADING.md collects the migration steps for each release's breaking component versions.
- The README is reorganized around a component catalog, and building, testing and code style move
  to CONTRIBUTING.md.
- Documentation uses American English spelling throughout, and Markdown wraps at 100 columns.
- The API docs document tag constants instead of their tag types.
- CI also builds for esp32, and for esp32p4 with ESP-IDF 5.5, and caches compiler output between
  runs.
- Component uploads run in batches, so a large release no longer fails partway through when the
  upload token expires.
- Components move into area directories (`components/<area>/<name>/`), one per section of the
  component catalog; projects that use them through `override_path` or a git checkout update their
  paths.
- The sdkconfig fragments and partition tables move into `config/`, and `just test <component>...`
  builds and runs only the named components' tests.

## v2026.11.08

Five new components add an image pipeline (JPEG decoding, and showing images on LCD and ePaper
panels) and an EL133UF1 Spectra 6 ePaper driver. ESP-IDF 6.1 is supported, and many components take
breaking API changes; those shared across components are summarized under Upgrading. Only components
that changed since v2026.08.07 are listed, each with its new version.

### Upgrading

These changes apply across many of the components listed below:

- **Panels write framebuffers.** LCD and ePaper framebuffers and gfx canvases no longer flush
  themselves; pass them to the panel's `write` / `write_rows`.
- **Required config fields.** Fields with no safe default are `idfxx::required<T>`, so leaving one
  out of a designated initializer is a compile error.
- **Driver defaults are `std::optional`.** Fields that used 0 to mean "driver default" are
  `std::optional`, with `std::nullopt` letting the driver choose. Explicit meaningless values fail
  with `errc::invalid_arg`.
- **quanta.** The thermo, frequency and electro dependencies are replaced by `cleishm/quanta`
  `^0.1.0`. Types move to `quanta::thermo::`, `quanta::frequency::` and `quanta::electro::`, and
  headers to `<quanta/...>`. Format specs render a quantity in its own unit; use `{:b.1f}` for the
  base unit.
- **Throwing callbacks.** A user callback that throws, when run from an ESP-IDF task or C code, is
  logged instead of terminating the program.
- **`explicit` constructors.** Multi-argument throwing constructors are `explicit`, so
  copy-list-initialization no longer compiles.

### New components

- `idfxx_image` `1.0.0` — pixel image views and buffers, EXIF orientation, and a `renderer` that
  crops, scales and rotates a decoded image onto a screen area in bounded memory
- `idfxx_jpeg` `1.0.0` — baseline and progressive JPEG decoding from any `idfxx::byte_source`, with
  M/8 scaling, EXIF orientation and an optional memory limit
- `idfxx_lcd_image` `1.0.0` — `write_image()` shows a decoded image on an RGB565 LCD panel, streamed
  in bands, with an optional overlay callback
- `idfxx_epaper_image` `1.0.0` — `write_image()` shows a decoded image on an ePaper panel, dithered
  using a calibration of the panel's real inks; includes calibrations for the EL133UF1 and GDEY075T7
- `idfxx_epaper_el133uf1` `1.0.0` — EL133UF1 13.3" Spectra 6 ePaper driver (Seeed T133A01, as in the
  reTerminal E1004), in six-color and monochrome

### Breaking changes

- `idfxx_lcd` `3.0.0` — `panel::write`, `write_rows` and `write_region` replace the framebuffers'
  `flush*` methods. The deprecated `idfxx::lcd::panel_io` alias is removed; use `idfxx::panel_io`
  and depend on idfxx_panel_io directly. Over SPI, draws wait for the transfer to finish, so the
  buffer can be reused at once
- `idfxx_lcd_ili9341` `3.0.0` — requires idfxx_lcd `^3.0.0`
- `idfxx_lcd_ssd1306` `2.0.0` — requires idfxx_lcd `^3.0.0`; adds `config::contrast`
- `idfxx_gfx` `2.0.0` — `canvas::flush` is removed, and `render_banded` writes each band with
  `dest.try_write`. Adds `gfx::rotated` for drawing on a surface mounted a quarter turn
- `idfxx_epaper` `2.0.0` — `start_refresh()` returns a future, replacing the `wait*` methods. Adds
  Spectra 6 (`color6`), selectable border drive, `restore_baseline` (keeps partial refreshes working
  after a wake or a deep-sleep reboot) and `write_inks`. Unsupported color or refresh modes fail
  with `errc::not_supported`; drivers implement new `do_supports` hooks
- `idfxx_epaper_ssd1680` `2.0.0` — a refresh returns once the update starts. Grayscale fast and
  partial refreshes fail with `errc::not_supported`. Adds `restore_baseline`, with a
  `deep_sleep_partial` example
- `idfxx_epaper_uc8179` `2.0.0` — a refresh returns once the update starts. Adds border drive and
  the `gray4_frame_rate` / `gray4_source_voltage` settings. Gray levels differ from before, so redo
  existing gray calibrations. Grayscale fast and partial refreshes fail with `errc::not_supported`.
  Adds `restore_baseline`
- `idfxx_panel_io` `2.0.0` — required fields in `spi_config` and `i2c_config`.
  `spi_config::trans_queue_depth` defaults to 10; the old default of 0 aborted. Requires idfxx_spi
  and idfxx_i2c `^2.0.0`
- `idfxx_spi` `2.0.0` — `max_transfer_sz` and `duty_cycle_pos` are optional. Adds `dma_burst_size`
  (ESP-IDF 6.1)
- `idfxx_i2c` `2.0.0` — the bus's `sda`, `scl` and `frequency` are required, and the device's
  `scl_speed` and `scl_wait_us` are optional. Register-access delays are honored in full
- `idfxx_console` `2.0.0` — transports without settings are selected by tag:
  `repl(cfg, repl::usb_cdc)`, `repl::usb_serial_jtag`, or the new `repl::stdio` (ESP-IDF 6.1).
  `command::name` is required
- `idfxx_http_client` `2.0.0` — fields the driver defaults are optional. Timeouts report
  `client::errc::eagain`, and a timed-out write no longer reports success. Adds `open_chunked()` for
  streamed request bodies and `get_response_header()` (ESP-IDF 6.0)
- `idfxx_http_server` `2.0.0` — config defaults come from Kconfig or are optional, and the protected
  `_populate_httpd_config` returns `result<void>`. Adds error handlers (`on_error`,
  `http::status_code`), plus `bind_to_device` and incremental WebSocket reads on ESP-IDF 6.1. The
  WebSocket API now compiles, and a session's socket is no longer leaked when `on_session_close` is
  set
- `idfxx_https_server` `3.0.0` — requires idfxx_http_server `^2.0.0`; `handshake_timeout` is
  optional. An `on_session_open` error now rejects the session
- `idfxx_wifi` `3.0.0` — FTM fields use typed units (`picoseconds`, `nanoseconds`,
  `quanta::spatial::centimeters`), and `sta_config::listen_interval` is optional. Replacing a
  sniffer callback no longer races with packets in flight. Adds ESP-IDF 6.1 options
- `idfxx_net` `2.0.0` — `raw_socket::config::protocol` is required. Timeouts on blocking sockets
  fail with `errc::timed_out`, as documented. Stream sockets and channels are byte sources
- `idfxx_netif` `2.0.0` — `key()` and `description()` return `std::string_view`. Adds static IPv6
  neighbor entries (ESP-IDF 6.1)
- `idfxx_task` `2.0.0` — `name()` and `current_name()` return `std::string_view`
- `idfxx_adc` `2.0.0` — uses quanta; `pin` and `pins` are required
- `idfxx_dht` `2.0.0` — uses quanta; `pin` is required
- `idfxx_ds18x20` `3.0.0` — uses quanta
- `idfxx_pwm` `3.0.0` — uses quanta; `timer::config::frequency` is required
- `idfxx_button` `2.0.0` — `pin` and `callback` are required. Adds an extended-press event
- `idfxx_rotary_encoder` `2.0.0` — `pin_a`, `pin_b` and `callback` are required
- `idfxx_lcd_touch` `3.0.0` — `x_max` and `y_max` are required
- `idfxx_lcd_touch_stmpe610` `3.0.0` — requires idfxx_lcd_touch `^3.0.0` and idfxx_panel_io `^2.0.0`
- `idfxx_radio` `2.0.0` — adds `probe()`, and implementers must provide `do_probe()`. Uses quanta,
  and `lora_link::frequency` is required. An oversized packet fails with `errc::invalid_size`
  instead of being truncated
- `idfxx_radio_sx126x` `2.0.0` — `cs`, `busy` and `dio1` are required. Construction fails with
  `errc::not_found` if no chip answers. Fixes missed IRQs at SPI clocks of 10 MHz and above, and a
  slow wake from sleep that logged a false BUSY timeout

### Enhancements

- `idfxx_core` `1.2.0` — adds `required<T>`, the `byte_source` concept (with memory and `FILE*`
  sources), `chrono::rtc_clock` and `chrono::picoseconds`. `invalid_arg`, `not_supported`, `timeout`
  and `not_allowed` compare equal to their `std::errc` counterparts. `delay()` never returns early
- `idfxx_partition` `1.1.0` — adds `partition_source` and `mmap_config`; the `mmap` overloads taking
  a bare `mmap_memory` are deprecated
- `idfxx_timer` `1.1.0` — adds `stop_and_wait`, absolute-time starts and `restart`
- `idfxx_sleep` `1.1.0` — adds GPIO wake edges and `deep_sleep_gpio_wakeup_status()` (ESP-IDF 6.1).
  On ESP-IDF 6.1, deep sleep is refused when the calling task's stack is in PSRAM
- `idfxx_nvs` `1.1.0` — stores `float` and `double` values (ESP-IDF 6.1)
- `idfxx_ota` `1.1.0` — adds ESP-IDF 6.1 error codes, `set_boot_partition(skip_validation)`,
  `check_image_validity` and `image_flash_mode`
- `idfxx_gpio` `1.1.0` — adds a formatter for `gpio::mode`. Control functions are placed in IRAM
  with `CONFIG_GPIO_CTRL_FUNC_IN_IRAM`
- `idfxx_hw_support` `1.1.0` — adds `intr_flag::shared_private` and new chip models

### Fixes

- `idfxx_event` `1.0.2` — a listener that throws no longer stops event dispatch
- `idfxx_event_group` `1.0.2`, `idfxx_queue` `1.0.2`, `idfxx_onewire` `1.0.2`, `idfxx_http` `1.0.2`
  — headers include `sdkconfig.h` themselves
- `idfxx_log` `1.0.2`, `idfxx_font` `1.0.1`, `idfxx_font_spleen` `1.0.1` — documentation fixes

### Other changes

- CI builds against ESP-IDF v6.1; v5.5 remains the minimum.
- Every example has a README, shown on the ESP Component Registry.
- CI cancels superseded builds, and skips rebuilding main when a pull request already built the same
  tree.
- The API docs include conditionally compiled APIs.

## v2026.08.07

Four new components: the panel I/O transport is now a component of its own, and a new ePaper stack
builds on it with an abstract panel interface and SSD1680 and UC8179 drivers. The LCD drivers move
onto the extracted transport, keeping a deprecated alias so existing code compiles unchanged. Only
components that changed since v2026.07.26 are listed, each with its new version.

### New components

- `idfxx_panel_io` `1.0.0` — panel I/O interface for SPI- and I2C-connected displays
  (`idfxx::panel_io`), moved out of `idfxx_lcd` so display drivers can depend on the I/O transport
  without the LCD panel, color, and framebuffer APIs
- `idfxx_epaper` `1.0.0` — abstract ePaper panel interface (`idfxx::epaper::panel`) with
  ePaper-native vocabulary: framebuffer writes to controller RAM, explicit full/fast/partial
  refreshes, BUSY waiting, deep sleep, and wake. Includes a 1-bpp `mono_framebuffer` and a two-plane
  `gray4_framebuffer` for 4-level grayscale, both satisfying the `idfxx::gfx::pixel_surface` concept
  for use with gfx canvases and banded rendering
- `idfxx_epaper_ssd1680` `1.0.0` — SSD1680 ePaper panel driver (up to 176x296, e.g. the 2.13"
  122x250 panel), supporting full, fast, and partial refreshes and 4-level grayscale via a
  register-written waveform
- `idfxx_epaper_uc8179` `1.0.0` — UC8179 ePaper panel driver (up to 800x600, e.g. the 7.5" 800x480
  panel), supporting full, fast, and partial refreshes and 4-level grayscale; the controller
  maintains the previous frame itself, so the driver keeps no host-side shadow copy

### Enhancements

- `idfxx_lcd` `2.2.0` — the panel I/O class moved to the new `idfxx_panel_io` component as
  `idfxx::panel_io`; `<idfxx/lcd/panel_io>` remains as a compatibility header providing the
  deprecated `idfxx::lcd::panel_io` alias, so existing code compiles unchanged
- `idfxx_lcd_ili9341` `2.2.0` — constructs from `idfxx::panel_io` (the new home of the panel I/O
  class; the deprecated alias names the same type, so existing code compiles unchanged)
- `idfxx_lcd_ssd1306` `1.1.0` — constructs from `idfxx::panel_io` (the new home of the panel I/O
  class; the deprecated alias names the same type, so existing code compiles unchanged)
- `idfxx_lcd_touch_stmpe610` `2.1.0` — constructs from `idfxx::panel_io`, and the `idfxx_lcd`
  dependency is replaced by `idfxx_panel_io`

### Fixes

- `idfxx_https_server` `2.0.1` — `ssl_server::make()` no longer fails to compile against ESP-IDF
  releases after v6.0.2, where `HTTPD_SSL_CONFIG_DEFAULT()` stopped initializing the deprecated
  `use_secure_element` member that remains in `httpd_ssl_config_t`. Leaving it value-initialized is
  correct — setting the deprecated members makes `httpd_ssl_start()` fail — but the resulting
  missing-field-initializer warning was fatal under `-Werror` in C++
- `idfxx_gfx` `1.0.1` — the examples construct `idfxx::panel_io` from the new `idfxx_panel_io`
  component
- `idfxx_lcd_touch` `2.0.1` — updated documentation references to `idfxx::panel_io`, the new home of
  the panel I/O class
- `idfxx_spi` `1.1.1` — updated documentation references to `idfxx::panel_io`, the new home of the
  panel I/O class

### Other changes

- CI pins ESP-IDF to a specific point release (v6.0.2) and a weekly workflow opens a pull request
  when a newer one appears, so toolchain updates land deliberately instead of silently changing
  every build.
- Component uploads are verified against the registry after publishing, rather than trusting the
  upload tool's exit status — it reports failure for uploads that in fact succeed moments later.
- Branch protection gates on a single required check that aggregates the build matrix, so adding a
  matrix entry no longer requires updating the protection rule.
- The build discovers the local ESP-IDF installation instead of hardcoding a path.

## v2026.07.26

Eight new components — LoRa radio support, ADC acquisition, a DHT sensor driver, an SSD1306 OLED
driver, and a bitmap graphics/font stack — plus breaking refinements to the WiFi, PWM, HTTPS server,
and DS18x20 APIs. Only components that changed since v2026.06.11 are listed, each with its new
version.

### New components

- `idfxx_radio` `1.0.0` — abstract LoRa transceiver interface (`idfxx::radio::lora_transceiver`)
  with shared LoRa types, constexpr time-on-air and duty-cycle helpers, and a typed event base. A
  link is configured in one call with `configure(lora_link)`, covering frequency, output power,
  modulation, packet framing, and network; the transceiver caches the applied modulation and framing
  and exposes them through `modulation()` and `packet_params()`. Power and signal quantities use
  electro decibel types
- `idfxx_radio_sx126x` `1.0.0` — Semtech SX126x family driver (SX1261/SX1262/SX1268) selecting PA
  configuration and output-power limits per chip variant, with blocking, future-based, and
  event-loop APIs, duty-cycled receive, and channel-activity detection
- `idfxx_adc` `1.0.0` — one-shot and continuous ADC reads with calibrated voltages: `adc::input`
  reads a single analog input on demand (with optional external voltage-divider scaling), and
  `adc::sampler` converts one or more pins round-robin at a fixed rate on ADC1's digital controller
  with blocking or timed reads and an overrun counter
- `idfxx_dht` `1.0.0` — DHT11/DHT22 temperature and humidity driver using RMT capture, with a pure
  hardware-free decoder that locates the response preamble at any phase and verifies the frame
  checksum, and enforcement of the sensor's minimum sampling period
- `idfxx_lcd_ssd1306` `1.0.0` — SSD1306 monochrome OLED panel driver (128x64 / 128x32) over I2C,
  including `set_contrast()`/`try_set_contrast()` across the full 0x00–0xFF range
- `idfxx_gfx` `1.0.0` — drawing primitives for pixel surfaces: filled and outlined rectangles,
  lines, and bitmap-font text with integer scaling, over a structural `pixel_surface` concept
  satisfied by both `idfxx_lcd` framebuffers
- `idfxx_font` `1.0.0` — fixed-cell bitmap font model and constexpr text metrics, with a BDF-to-C
  converter script for adding fonts
- `idfxx_font_spleen` `1.0.0` — the Spleen 5x8 and 8x16 bitmap fonts (BSD-2-Clause) as idfxx font
  data, one translation unit per font so unused fonts are dropped at link time

### Breaking changes

- `idfxx_wifi` `2.0.0` — renamed the netif factories `create_default_sta_netif()` /
  `create_default_ap_netif()` to `make_sta_netif()` / `make_ap_netif()`, and moved signal quantities
  onto electro decibel types (RSSI fields and the scan threshold are `electro::dbm`; the
  max-TX-power accessors take and return `electro::centi_dbm`, matching the hardware's 0.25 dBm
  resolution). Adds `connect_sta()`, which configures, connects, and waits for an IPv4 address in
  one call with a caller-supplied timeout, plus equality operators on the config, record, and
  event-data structs and `[[nodiscard]]` on result-returning functions
- `idfxx_pwm` `2.0.0` — `fill_multi_fade_params()` now takes the maximum fade duration as any chrono
  duration instead of a raw millisecond count, rounding up to whole milliseconds
- `idfxx_https_server` `2.0.0` — removed the `ssl_server` secure-element config field. ESP-IDF
  dropped `use_secure_element` from `httpd_ssl_config_t` in v6.0.2, and the field only ever
  functioned with the external esp-cryptoauthlib component and dedicated hardware
- `idfxx_ds18x20` `2.0.0` — raised the public `thermo` dependency to `^2.0.0`. thermo 2.0.0 removes
  the `celsius_real` / `kelvin_real` / `fahrenheit_real` typedefs and changes `millifahrenheit`
  counts by 10×; because `thermo::millicelsius` appears in this component's public API, callers
  rendering temperatures via `temperature_cast<thermo::celsius_real>` must switch to applying a
  floating-point format spec directly (`std::format("{:.1f}", temp)`)

### Enhancements

- `idfxx_lcd` `2.1.0` — added I2C panel I/O (`panel_io::i2c_config` and construction from an
  `idfxx::i2c::master_bus`), `draw_bitmap`/`invert_color` on the `panel` base class, default
  implementations for every `panel` hook except `do_idf_handle()` (existing drivers compile
  unchanged; new drivers need only supply their panel handle), `width()`/`height()` on the `panel`
  base class reporting native dimensions, a `mono_framebuffer` helper for monochrome (1-bpp,
  page-packed) displays with full-frame, row-band, and rectangular-region flushes, an `rgb565` color
  value type stored in panel byte order, an `rgb565_framebuffer` helper for 16-bpp color displays
  with offset flushes for band-at-a-time rendering, and a shared internal panel-creation helper for
  esp_lcd-based drivers
- `idfxx_lcd_ili9341` `2.1.0` — panels now report `width()`/`height()`, and the example and
  documentation draw via `panel::draw_bitmap` instead of the raw ESP-IDF handle

### Fixes

- `idfxx_spi` `1.1.0` — `master_device` locking is now real mutual exclusion. The Lockable
  implementation previously mapped straight onto `spi_device_acquire_bus`, which arbitrates between
  devices rather than between threads sharing one device: `lock()` discarded acquisition failures so
  a `std::lock_guard` could silently proceed unserialized, and `try_lock()` passed a finite timeout
  the driver rejects outright, so it always returned false. Locking is now composed from a
  per-device recursive mutex plus bus acquisition on the outermost lock, polling transactions take
  the same mutex internally, and a failed acquisition fails loudly instead of continuing unlocked
- `idfxx_core` `1.1.1` — fixed the `flags<E>` bitwise operators (`|`, `&`, `^`, `-`, `~`) for enums
  with an underlying type smaller than `int` (e.g. `uint16_t`), where integer promotion made the
  result a narrowing error and combining such flags failed to compile
- `idfxx_netif` `1.1.1` — updated documentation references to the renamed
  `idfxx::wifi::make_sta_netif()` factory

### Other changes

- The test app partition layouts now use a single OTA slot: the suite only reads `ota_0` (never
  writes a second image), and the full suite no longer fits the two-slot 4MB layout on the IDF 5.5
  toolchain.
- Added a `Justfile` capturing the common build, flash, monitor, format, docs, config-matrix, and
  QEMU test tasks.

## v2026.06.11

Maintenance release: two new components, an LCD API alignment, and broader target support across the
library. Only components that changed since v2026.04.24 are listed, each with its new version.

### New components

- `idfxx_net` `1.0.0` — type-safe IP transport with `ipv4`/`ipv6` address types and `LWIP_IPV6=0`
  build support
- `idfxx_sleep` `1.0.0` — light and deep sleep with wakeup-source configuration

### Breaking changes

- `idfxx_lcd` `2.0.0`, `idfxx_lcd_ili9341` `2.0.0`, `idfxx_lcd_touch` `2.0.0`,
  `idfxx_lcd_touch_stmpe610` `2.0.0` — reworked the panel and touch interfaces onto the non-virtual
  interface (NVI) pattern with verb-based method names, updated teardown attributes, and clarified
  moved-from semantics. Code that subclassed these interfaces or called the prior method names must
  be updated.

### Enhancements

- `idfxx_core` `1.1.0` — added `ipv4_*`/`ipv6_*` address type names (`ip4_*`/`ip6_*` retained as
  deprecated aliases), `ipv6_info` parity, `std::format` spec handling, and namespaced `errc` values
  in place of leaked `std::errc` codes
- `idfxx_netif` `1.1.0` — aligned with the new `ipv4`/`ipv6` core types and added `LWIP_IPV6=0`
  build support
- `idfxx_event_group` `1.0.1` — wait mode now defaults to "all", added mode-less wait overloads, and
  relaxed `[[nodiscard]]` on exception-throwing waits

### Other changes

- Removed per-component `targets:` restrictions so every component builds for all supported targets,
  and added esp32p4 to CI.
- Patch releases (`1.0.1`) across the remaining changed components — `idfxx_button`,
  `idfxx_console`, `idfxx_ds18x20`, `idfxx_event`, `idfxx_gpio`, `idfxx_http`, `idfxx_http_client`,
  `idfxx_http_server`, `idfxx_https_server`, `idfxx_hw_support`, `idfxx_i2c`, `idfxx_log`,
  `idfxx_nvs`, `idfxx_onewire`, `idfxx_ota`, `idfxx_partition`, `idfxx_pwm`, `idfxx_queue`,
  `idfxx_rotary_encoder`, `idfxx_spi`, `idfxx_task`, `idfxx_timer`, `idfxx_wifi` — picking up the
  interface alignment, target changes, and `errc` namespacing where applicable.

## v2026.04.24 — Initial public release

First public release of idfxx. All 30 components published at version `1.0.0`.

### Components

**Core infrastructure**

- `idfxx_core` — base utilities (error handling, memory allocators, chrono, flags)
- `idfxx_log` — structured logging
- `idfxx_event` — event loop wrapper
- `idfxx_event_group` — FreeRTOS event group wrapper
- `idfxx_queue` — FreeRTOS queue wrapper
- `idfxx_task` — FreeRTOS task wrapper
- `idfxx_timer` — high-resolution timer
- `idfxx_hw_support` — hardware interrupt allocation

**System services**

- `idfxx_console` — console REPL
- `idfxx_nvs` — non-volatile storage
- `idfxx_ota` — over-the-air updates
- `idfxx_partition` — partition table access

**Networking**

- `idfxx_netif` — network interface management
- `idfxx_wifi` — Wi-Fi station and AP
- `idfxx_http` — HTTP shared types
- `idfxx_http_client` — HTTP client
- `idfxx_http_server` — HTTP server
- `idfxx_https_server` — HTTPS server

**Peripheral drivers**

- `idfxx_gpio` — GPIO with ISR support
- `idfxx_spi` — SPI master bus and devices
- `idfxx_i2c` — I2C master bus and devices
- `idfxx_onewire` — 1-Wire bus
- `idfxx_pwm` — LEDC-based PWM
- `idfxx_button` — debounced button input
- `idfxx_rotary_encoder` — quadrature rotary encoder

**Display drivers**

- `idfxx_lcd` — LCD panel I/O interface
- `idfxx_lcd_ili9341` — ILI9341 LCD controller (240x320)
- `idfxx_lcd_touch` — LCD touch controller interface
- `idfxx_lcd_touch_stmpe610` — STMPE610 resistive touch driver

**Sensor drivers**

- `idfxx_ds18x20` — DS18B20/DS18S20 1-Wire temperature sensors

See [README.md](README.md) for an overview, install instructions, and usage examples.

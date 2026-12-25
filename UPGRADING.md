# Upgrading

This file lists the upgrade steps for each component version that has breaking changes, for
components whose migration needs more than the one-line summary in [CHANGELOG.md](CHANGELOG.md). The
changelog summarizes every change in each release, including the changes shared across components.
This file gives the per-component details. Releases are listed newest first. Changes that are
not yet released are under Unreleased.

## Unreleased

### idfxx_button 2.0.2 → 3.0.0

- `config::enable_pull` is renamed to `internal_pull`.

### idfxx_core 1.4.0 → 2.0.0

- `tick_clock::rep` is `int64_t`, so `tick_clock::duration` is signed. In 1.x, `rep` was
  `TickType_t`. The clock adds the FreeRTOS tick overflow count to the tick count, so it never
  wraps. Code that stores `tick_clock::now().time_since_epoch().count()` in a `TickType_t` must use
  `tick_clock::rep` instead. The low 32 bits of the count equal the value that
  `xTaskGetTickCount()` returns.
- `tick_clock::now_from_isr()` is removed. In an ISR, use `std::chrono::steady_clock`,
  `rtc_clock` or `esp_timer_get_time()`.
- `chrono::ticks()` gives 0 for a zero or negative duration. It gives `portMAX_DELAY - 1` for a
  duration that is longer than the longest finite wait. In 1.x, a negative timeout waited almost
  without a limit, and a duration above about 71 minutes at 1000 Hz gave a short or arbitrary
  wait. A call that is given a negative timeout now returns at once.
- A `task_priority` made from a constant is checked when the code is compiled. A constant above
  `task_priority::max()`, which is `configMAX_PRIORITIES - 1`, does not compile. Make a priority
  from a value that is known only when the code runs with `task_priority::make(value)`, which
  returns `result<task_priority>`. In 1.x, `task_priority` took any `unsigned int`.

### idfxx_http_client 3.0.1 → 4.0.0

- `open(int)` and `try_open(int)` are removed. Call `open()` or `try_open()` with a `size_t`. An
  `int` argument converts to `size_t`.
- `config::port` is `std::optional<uint16_t>`. In 3.x, it was `std::optional<int>`.
- `config::keep_alive_enable` is renamed to `keep_alive`.
- `config::keep_alive_count` is `std::optional<uint32_t>`. In 3.x, it was `std::optional<int>`.
- The keep-alive idle time plus the count times the interval is limited to `UINT32_MAX` milliseconds
  (about 49.7 days). A longer combination is shortened: the idle time is kept, and the count is
  reduced first, then the interval. A value that is not set can also be shortened. In 3.x, each
  value was passed on alone, and a combination that was too long made the connection close early.
- `set_header()` and `set_username()` throw `std::system_error` on failure and are available only
  with `CONFIG_COMPILER_CXX_EXCEPTIONS`. The new `try_set_header()` and `try_set_username()` return
  a result and are always available. In 3.x, `set_header()` and `set_username()` returned nothing
  and were available without exceptions.
- `set_header()` fails with `idfxx::errc::invalid_arg` if the header name is not valid. A carriage
  return, line feed or null character in a header value, a URL, a username or the `host`, `path`,
  `query` or `user_agent` setting also fails with `idfxx::errc::invalid_arg`. In 3.x, such text in
  a header or a config setting was sent as given and could add headers to the request.
- Creating a client with a malformed `url`, or with neither a `url` nor both a `host` and a `path`,
  fails with `idfxx::errc::invalid_arg`. In 3.x, it threw `std::bad_alloc`, or aborted the program
  when exceptions were disabled.

### idfxx_http_server 3.1.0 → 4.0.0

- `request::read_body()` and `request::try_read_body()` read at most `config::max_body_size` bytes,
  which is a new field. The default is 16 KiB (16384 bytes). If more is left to read, they fail with
  `idfxx::errc::invalid_size`. Existing calls still compile, but they now reject a larger body when
  the program runs. If the handler returns that error or lets the exception escape, the server
  responds with 413 (Content Too Large) and closes the connection. If a handler accepts larger
  bodies, set `config::max_body_size`, or read the body in parts with `request::read()`. In 3.x, the
  calls allocated the size that the client sent in `Content-Length`. As a result, one request could
  use up the heap and abort the program.
- `config::recv_wait_timeout` and `config::send_wait_timeout` are
  `std::optional<std::chrono::seconds>`. `std::nullopt` means no limit. A timeout of zero or less
  fails with `idfxx::errc::invalid_arg`. In 3.x, a timeout of 0 meant no limit.
- `config::linger_timeout` is `std::optional<std::chrono::seconds>`, and `config::enable_so_linger`
  is removed. Remove `.enable_so_linger = true`. If the config did not set `linger_timeout`, set it
  to 0 seconds to keep the behavior. If `enable_so_linger` was false, remove `linger_timeout` too:
  a timeout now turns lingering on. The field is only available when `CONFIG_LWIP_SO_LINGER` is
  enabled. Without that option, lingering never had an effect.
- A negative `config::linger_timeout` fails with `idfxx::errc::invalid_arg`. A timeout longer than
  32767 seconds (about 9.1 hours) is shortened to 32767 seconds. In 3.x, such a timeout turned
  lingering off.
- `config::keep_alive_enable` is renamed to `keep_alive`, and `config::lru_purge_enable` is renamed
  to `lru_purge`.
- `config::keep_alive_count` is `std::optional<uint32_t>`. In 3.x, it was `std::optional<int>`.
- `error_status::from()` is replaced by `error_status::make()`, which returns `result<error_status>`
  and fails with `idfxx::errc::invalid_arg` for a code that is not an error status. In 3.x, `from()`
  returned `std::optional<error_status>`.
- The keep-alive idle time plus the count times the interval is limited to `UINT32_MAX` milliseconds
  (about 49.7 days). A longer combination is shortened: the idle time is kept, and the count is
  reduced first, then the interval. A value that is not set can also be shortened. In 3.x, each
  value was passed on alone, and a combination that was too long made the connection close early.

### idfxx_https_server 4.0.1 → 5.0.0

- `request::read_body()` and `request::try_read_body()` read at most `config::max_body_size` bytes,
  which is a new field. The default is 16 KiB (16384 bytes). If more is left to read, they fail with
  `idfxx::errc::invalid_size`. Existing calls still compile, but they now reject a larger body when
  the program runs. If the handler returns that error or lets the exception escape, the server
  responds with 413 (Content Too Large) and closes the connection. If a handler accepts larger
  bodies, set `config::max_body_size`, or read the body in parts with `request::read()`. In 4.x, the
  calls allocated the size that the client sent in `Content-Length`. As a result, one request could
  use up the heap and abort the program.
- `config::recv_wait_timeout` and `config::send_wait_timeout` are
  `std::optional<std::chrono::seconds>`. `std::nullopt` means no limit. A timeout of zero or less
  fails with `idfxx::errc::invalid_arg`. In 4.x, a timeout of 0 meant no limit.
- `config::linger_timeout` is `std::optional<std::chrono::seconds>`, and `config::enable_so_linger`
  is removed. Remove `.enable_so_linger = true`. If the config did not set `linger_timeout`, set it
  to 0 seconds to keep the behavior. If `enable_so_linger` was false, remove `linger_timeout` too:
  a timeout now turns lingering on. The field is only available when `CONFIG_LWIP_SO_LINGER` is
  enabled. Without that option, lingering never had an effect.
- A negative `config::linger_timeout` fails with `idfxx::errc::invalid_arg`. A timeout longer than
  32767 seconds (about 9.1 hours) is shortened to 32767 seconds. In 4.x, such a timeout turned
  lingering off.
- `config::keep_alive_enable` is renamed to `keep_alive`, and `config::lru_purge_enable` is renamed
  to `lru_purge`.
- `config::keep_alive_count` is `std::optional<uint32_t>`. In 4.x, it was `std::optional<int>`.
- The keep-alive idle time plus the count times the interval is limited to `UINT32_MAX` milliseconds
  (about 49.7 days). A longer combination is shortened: the idle time is kept, and the count is
  reduced first, then the interval. A value that is not set can also be shortened. In 4.x, each
  value was passed on alone, and a combination that was too long made the connection close early.

### idfxx_i2c 3.0.1 → 4.0.0

- `master_bus::config::enable_internal_pullup` is renamed to `internal_pullup`.
- `master_bus::scan_devices()` returns a `std::vector<uint16_t>`, the address type that the other
  I2C APIs take. In 3.x, it returned a `std::vector<uint8_t>`.
- `master_device::config::scl_wait_us` is replaced by `scl_wait`, a
  `std::optional<std::chrono::microseconds>`. A time of 0 or less fails with
  `idfxx::errc::invalid_arg`. In 3.x, only 0 failed.
- A `master_bus::config::glitch_ignore_cnt` above the target's maximum fails with
  `idfxx::errc::invalid_arg`. The maximum is 7 on the ESP32 and 15 on other targets. In 3.x, the
  hardware dropped the bits that did not fit, and the filter was weaker than requested.
- A bus frequency that is negative, and a bus frequency or `scl_speed` that does not fit in 32 bits,
  fail with `idfxx::errc::invalid_arg`. In 3.x, they were converted to a different frequency.

### idfxx_image 1.0.2 → 2.0.0

- `rect::x` and `rect::y` are `int`. In 1.x, they were `int32_t`, which is `long` on the ESP-IDF
  toolchains. Code that binds them to an `int32_t&` or prints them with `PRId32` must use `int`.

### idfxx_lcd 4.0.1 → 5.0.0

- `draw_bitmap()`, `try_draw_bitmap()` and the `do_draw_bitmap()` hook take `size_t` coordinates. In
  4.x, they took `int`. Change the parameters of `do_draw_bitmap()` overrides to `size_t`.
- A draw or write whose region reaches past `panel::max_coordinate()` (`INT_MAX`) fails with
  `idfxx::errc::invalid_arg`.

### idfxx_lcd_ssd1306 3.0.1 → 4.0.0

- `config::height` is `size_t`, the type that `height()` returns. In 3.x, it was `uint32_t`.

### idfxx_log 1.1.0 → 2.0.0

- `buffer_hex()`, `buffer_char()` and `buffer_hex_dump()`, both the free functions and the `logger`
  members, take the data as an `idfxx::byte_view` or a `std::string_view`. The forms that took a
  pointer and a `uint16_t` length, and the template for any range of 1-byte elements, are removed.
  - Replace a pointer and a length with `{ptr, len}`.
  - Pass a `std::vector<char>`, `std::array<char, N>` or `std::span<char>` as a `std::string_view`,
    or convert it with `std::as_bytes()`.
  - A `const char` array, such as a string literal, is read as a C string. Its bytes up to the
    first null character are logged, and the null character is not. In 1.x, every element of the
    array was logged, including the terminator.
  - A `char` array that is not `const` does not compile. Pass it as `{buf, n}` to log `n` bytes, or
    as `std::string_view{buf}` to read it as a C string. In 1.x, every element of the array was
    logged.
- Data longer than 65535 bytes is logged completely. In 1.x, only its first 65535 bytes were logged.

### idfxx_net 3.0.1 → 4.0.0

- `netconn::listener` takes the backlog as a `uint8_t` in its constructors, `make()`, `listen()` and
  `try_listen()`, and `default_backlog` is a `uint8_t`. In 3.x, these took an `int` and kept only
  its low 8 bits. Pass a backlog from 0 to 255.
- `listener::config::backlog` and `listener::default_backlog` are `uint8_t`. In 3.x, they were
  `int`.
- The keep-alive idle time plus the count times the interval is limited to `UINT32_MAX` milliseconds
  (about 49.7 days). A longer combination is shortened: the idle time is kept, and the count is
  reduced first, then the interval. A value that is not set can also be shortened. The
  `set_keep_idle()`, `set_keep_interval()` and `set_keep_count()` setters shorten the value that
  they set. In 3.x, a combination that was too long made the connection close early.
- A negative keep-alive time is set as 0. In 3.x, lwIP received it as a negative value, which
  wrapped to a very long time.
- `netconn` channels' `get_recv_timeout()` returns a `std::chrono::milliseconds`. In 3.x, it
  returned an `int` count of milliseconds.
- After `shutdown(direction::send)`, the connection of a `stream_socket` or a
  `netconn::stream_channel` ends when the peer closes too. The endpoints are then not available. Get
  the endpoints earlier if the code needs them after the end. A later `close()` or `shutdown()`
  succeeds. Later errors in the delivery of sent data are not reported. In 3.x, the endpoints stayed
  available for some time, and these calls could use memory that was already freed.
- A read from a `stream_socket` after the end of the stream returns the end again. In 3.x, it failed
  with `errc::not_connected`. A loop that reads until an error must stop at the end of the stream.
- After `shutdown(direction::receive)` or `shutdown()`, reads from a `stream_socket` or a
  `netconn::stream_channel` return the end of the stream, also a read that is blocked in another
  task. The same applies after `close()` of a `netconn::stream_channel`. In 3.x, these reads failed
  with `errc::not_connected`.
- `get_last_error()` and `idf_last_error()` of a socket do not report the normal end of a
  connection. In 3.x, they returned `errc::not_connected` and `ENOTCONN` for it.

### idfxx_onewire 2.0.1 → 3.0.0

- The family-filtered `search(family_code, max_devices)` and `try_search(family_code, max_devices)`
  are renamed to `search_family()` and `try_search_family()`. In 2.x, a call such as `search(0x28)`
  did not compile, because it matched both `search()` overloads.
- A call to `search()` or `try_search()` with one `uint8_t` argument still compiles, but it now
  passes the maximum number of devices and returns devices of every family. In 2.x, the argument was
  the family code. Change such calls to `search_family()` or `try_search_family()`.

### idfxx_panel_io 3.0.1 → 4.0.0

- `i2c_config::dc_bit_offset` is a `uint8_t`. In 3.x, it was an `unsigned int`.

### idfxx_partition 2.0.1 → 3.0.0

- `app_ota()` takes the OTA slot index as a `uint8_t`. In 2.x, it took an `unsigned`.
- A label of more than 16 characters matches no partition. `find()` and `try_find()` fail with
  `idfxx::errc::not_found`, and `find_all()` returns an empty vector. In 2.x, the label was
  shortened to 16 characters and could match another partition.

### idfxx_pwm 3.1.1 → 4.0.0

- `output_config::hpoint` is a `uint32_t`, the type that `set_duty_ticks()` takes. In 3.x, it was an
  `int`.
- `timer::ticks_max()` and `output::ticks_max()` are renamed to `max_ticks()`.
- A high point of `max_ticks()` or more fails with `idfxx::errc::invalid_arg`, both when an output
  starts and in `set_duty_ticks()`. In 3.x, starting an output dropped such a high point without an
  error.
- A duty of more than `max_ticks()` fails with `idfxx::errc::invalid_arg` in `set_duty_ticks()`. In
  3.x, the hardware received the value.
- An operation on an output that no longer drives its channel fails with
  `idfxx::errc::invalid_state`. This applies after the free function `stop()`, and after another
  output starts on the channel. In 3.x, the operation changed the channel.
- After an output is destroyed, or stopped with the free function `stop()`, the GPIO keeps driving
  the idle level. In 3.x, the GPIO was no longer driven. If another device then drives the same
  line, first make the GPIO an input with `gpio::set_direction()`.
- An output that starts on a GPIO that another output drives stops the other output. In 3.x, the new
  output lost its signal when the other output was destroyed.
- A new duty or a new fade stops a fade in progress, except on the ESP32. In 3.x, both waited until
  the fade ended. To keep the old behavior, start the first fade with `fade_mode::wait_done`.
- A fade with `fade_mode::wait_done` fails with `std::errc::operation_canceled` if the fade is
  stopped before its end. In 3.x, the wait had no error for this.
- On the ESP32, starting an output, setting a duty and starting a fade fail with
  `idfxx::errc::invalid_state` while the timer is paused. In 3.x, they could block until the timer
  was resumed.
- `register_fade_end_callback()` takes a `std::move_only_function<void()>`, and the callback runs in
  a task. In 3.x, it took a `std::move_only_function<bool() const>` that ran in ISR context, and the
  app crashed if the fade ended during a write to flash. A callback that returns a `bool` still
  compiles, and the value is ignored. In the callback, replace the FreeRTOS functions that end in
  `FromISR` with the functions for tasks. `fade_mode::wait_done` no longer waits until the callback
  has run.
- `multi_fade()` fails with `idfxx::errc::invalid_arg` if its steps move the duty out of the range
  [0, `max_ticks()`]. In 3.x, the duty jumped between 0% and 100%.
- `multi_fade()` waits for three PWM periods before the fade starts, and fails with
  `idfxx::errc::invalid_state` while the timer is paused. In 3.x, the app could abort if a change of
  the duty had not ended.
- `duty()`, `duty_ticks()` and `pulse_width()` return 0 for an output that no longer drives its
  channel. In 3.x, they returned the last duty.
- `set_period()` fails with `idfxx::errc::fail` for a period longer than 1 second. In 3.x, it failed
  with `idfxx::errc::invalid_arg`.
- A `fade_param` value of more than 1023 fails with `idfxx::errc::invalid_arg` in `multi_fade()`. In
  3.x, the hardware received only its low 10 bits.
- A timer that needs a different clock source than the other configured timers fails with
  `idfxx::errc::invalid_state`. In 3.x, it failed with `idfxx::errc::fail`.
- `timer::configure()` fails with `idfxx::errc::invalid_state` if it changes the resolution while an
  active output uses the timer. In 3.x, the outputs kept their duty in ticks of the old resolution,
  which changed their duty cycle. Destroy the outputs or stop them with the free function `stop()`,
  configure the timer, and start the outputs again.

### idfxx_radio 3.0.1 → 4.0.0

- The future of an operation that `standby()`, `sleep()` or the destruction of the driver cancels
  completes with `std::errc::operation_canceled`. In 3.x, it completed with
  `idfxx::errc::not_finished`.
- `start_listening()` fails with `idfxx::errc::invalid_state` while a transmit, a channel scan or a
  single-shot receive is in progress. In 3.x, it replaced the operation. Call `standby()` first to
  end the operation.
- `rx_duty_cycle_for()` returns longer listen windows. After the radio detects a preamble, it now
  listens at least until the end of the header. As a result, the radio uses more power. In 3.x, the
  radio could miss a packet.
- For packets with a fixed-length header, pass the `lora_packet_params` to the free function
  `rx_duty_cycle_for()` in place of the preamble length. The radio then listens at least until the
  end of the packet. The `rx_duty_cycle_for()` member uses the packet parameters of the radio.
- The `crc_error` event also reports a packet that the driver could not read from the chip.
- The setters, such as `set_frequency()` and `configure()`, fail with `idfxx::errc::invalid_state`
  while an operation or a listen is in progress. Call `standby()` first, change the settings, and
  start the listen again. In 3.x, they reported success, with no defined effect.
- `lora_modulation::low_data_rate_optimize` is a `std::optional<bool>`. When it is not set, the
  optimization is on if a symbol takes 16.38 ms or longer, for example at SF11 and SF12 with 125
  kHz. In 3.x, it was off unless set. Both ends of a link must use the same setting. For a link with
  a 3.x node at such a modulation, set it to `false`.
- Read the optimization in effect with `lora_modulation::is_low_data_rate_optimized()`. Code such as
  `if (mod.low_data_rate_optimize)` still compiles, but it now tests whether the field is set.
- `time_on_air()` is exact for SF5 and SF6. In 3.x, the result was approximate.
- `rx_duty_cycle_for()` takes `min_symbols` as a `std::optional<uint16_t>`. When it is not set, the
  radio observes 12 symbols at SF5 and SF6. In 3.x, it observed 8.
- Transceiver implementations:
  - Implement the new pure virtuals `do_reception_state()`, `do_output_power()` and `do_network()`.
  - Report `idfxx::errc::invalid_state` from the setters while an operation or a listen is in
    progress.
  - Complete the future of a canceled operation with `std::errc::operation_canceled`. The blocking
    calls with a timeout depend on this code.
  - Set `rx_info::received_at` if the driver knows when the packet ended.

### idfxx_radio_sx126x 3.0.1 → 4.0.0

See also idfxx_radio 4.0.0.

- After a warm start, the driver reads no packet and posts no events until one of these calls:
  - `adopt_pending()`, if it finds a packet. Call it to get a packet that the chip already holds. If
    it finds no packet, call `start_listening()` to receive later packets.
  - A start of a listen, receive, transmit or channel scan. A packet that the chip holds goes into
    the receive FIFO.
  - A setter. It ends the listen. A packet that the chip holds goes into the receive FIFO.
  - `standby()` or `sleep()`. They discard a packet that the chip holds.

  In 3.x, the driver read packets and posted events directly after a warm start.
- `adopt_pending()` fails with `idfxx::errc::invalid_crc` if the chip neither listens nor holds a
  packet, because a corrupt header can end a listen. It fails with `idfxx::errc::fail` if the packet
  could not be read. After both, start a new listen before the host sleeps. In 3.x, it returned
  `std::nullopt` for a chip that no longer listened. It still does so for a chip in sleep mode,
  which it cannot tell from a chip in a sleep window of a duty-cycled listen.
- `adopt_pending()` returns `std::nullopt` while the driver reads the packets itself, which it does
  after any of these calls. Use `read_received()` then. In 3.x, `adopt_pending()` read the chip at
  any time.
- After a warm start, call `set_packet_params()` before `start_receive()` or `receive()`. They write
  the packet parameters that the driver holds, as `start_listening()` and `transmit()` do. In 3.x,
  they used the parameters that the chip already had.
- A warm-started driver that the application does not use leaves the chip as it is when it is
  destroyed, and holds the CS pin high until the next driver starts. In 3.x, the destructor put the
  chip to sleep. Call `sleep()` to put it to sleep.
- After a duty-cycled listen receives a packet, the driver is in standby and `current_mode()`
  returns `chip_mode::stdby`. In 3.x, the chip also stopped listening, but `current_mode()` returned
  `chip_mode::rx`. Call `start_listening()` again after each packet, and after each `crc_error`
  event.
- The sleep window of a duty-cycled listen includes the time that the chip needs to go to sleep and
  to wake: 1 ms plus the TCXO start-up time. In 3.x, the chip added this time to the sleep window.
  Do not subtract it from windows that you calculate.
- A duty-cycled listen fails with `idfxx::errc::invalid_arg` if its sleep window is shorter than
  1016 µs plus the TCXO start-up time, or if its listen window is shorter than 16 µs. In 3.x, any
  window above 0 was accepted. If the radio has a TCXO, use the `rx_duty_cycle_for()` member, or
  pass this shortest sleep window to the free function as `min_sleep`.
- A status call or a register access fails with `idfxx::errc::timeout` in a sleep window of a
  duty-cycled listen that is longer than `config::busy_timeout`. In 3.x, it woke the chip.
- After `sleep(sleep_mode::cold)`, the driver restores all its settings on the next use. In 3.x, the
  application had to set them again. Remove that code. Values that were written with
  `write_register()` or `write_command()` are still lost.
- A cold start sets the modulation `lora_modulation{}`. In 3.x, the chip kept its own reset values
  until `set_modulation()`.
- `cad_params::det_peak` and `cad_params::det_min` are `std::optional<uint8_t>`. When they are not
  set, the driver selects them from the modulation. In 3.x, the defaults were 22 and 10 for every
  modulation.
- The SPI bus must transfer at least 260 bytes at once. Otherwise, construction fails with
  `idfxx::errc::invalid_arg`. Do not disable the DMA of the bus. In 3.x, long packets failed.
- A `tcxo_config::voltage` outside 1600 to 3300 mV fails with `idfxx::errc::invalid_arg`. In 3.x,
  the driver used the nearest voltage.
- A receive whose packet cannot be read from the chip completes with the SPI error, or with
  `idfxx::errc::fail` if BUSY stays high. In 3.x, it always completed with `idfxx::errc::fail`. A
  receive that ends with a header error completes with `idfxx::errc::invalid_crc`. In 3.x, it could
  wait without end.
- `set_frequency()` fails with `idfxx::errc::invalid_arg` for a frequency outside the range of the
  chip: 150–960 MHz for the SX1261 and SX1262, and 410–810 MHz for the SX1268. In 3.x, the chip
  received the value.
- On the SX1261, `set_output_power()` fails with `idfxx::errc::invalid_arg` for +15 dBm at 400 MHz
  and below, where this power can damage the chip. `set_frequency()` to such a frequency lowers
  +15 dBm to +14 dBm. After a warm start, call `set_frequency()` before you set +15 dBm. In 3.x,
  +15 dBm was accepted at every frequency.
- The driver keeps up to 8 events while the event queue is full, and then drops events. In 3.x, the
  driver waited until the queue had space. During a listen, a dropped `rx_done` event leaves its
  packet in the receive FIFO. To get such a packet, call `read_received()` until it fails with
  `idfxx::errc::not_found`.
- `config::dio1_mask` selects only the IRQs that raise DIO1. The driver also handles the other IRQs,
  up to 1 second late, and posts their `tx_done`, `rx_done` and `cad_done` events. `irq_status()`
  can return them. A packet that fails its CRC check is discarded with a `crc_error` event, whatever
  the mask is. In 3.x, the chip recorded only the IRQs in the mask, and a mask without `crc_err`
  delivered such a packet as `rx_done`.
- The driver holds the `rxen` and `txen` pins with the GPIO hold in every mode except transmit. A
  held pin does not change its level. The hold stays in effect after a reset, and after the
  destruction of a warm-started driver that the application did not use. To drive such a pin without
  the driver, first release it with `hold_disable()`. In 3.x, the driver did not hold the pins.
- `current_mode()` returns `chip_mode::stdby` after a setter, a status call or a register access
  wakes a sleeping chip. In 3.x, it returned `chip_mode::sleep`, although the chip was awake. Call
  `sleep()` again after such a call.

### idfxx_spi 3.0.1 → 4.0.0

- `master_device::config::queue_size` is a `uint16_t`. In 3.x, it was an `int`. A queue size of 0
  fails with `idfxx::errc::invalid_arg`. In 3.x, a queue size below 1 made FreeRTOS abort.
- Blocking transactions count toward `master_device::config::queue_size`. In 3.x, only transactions
  from `queue_trans()` did.
- `queue_trans()` and the blocking calls wait while another task holds the device's `lock()`, or
  runs a polling transaction on the device. The timeout of `queue_trans()` covers this wait. In 3.x,
  they did not wait for the lock, and failed with `idfxx::errc::invalid_state` during a polling
  transaction.
- `lock()` and the polling calls wait, and `try_lock()` returns false, while another task starts a
  transaction on the device. If the queue is full, this lasts until a transaction has finished. In
  3.x, they did not wait for a task that called `queue_trans()` or a blocking call.
- While a task holds the `lock()` of a device, it must not call `queue_trans()` on another device of
  the same bus. The call waits forever if a different task is waiting for the bus to start a polling
  transaction on that other device, or if the queue of that device is full. In 3.x, it waited
  forever only if the queue was full.

### idfxx_task 3.0.0 → 4.0.0

- `self::try_set_priority()` is removed. `self::set_priority()` returns `void`, is `noexcept`, and
  is available without `CONFIG_COMPILER_CXX_EXCEPTIONS`. Changing the priority of the current task
  does not fail, because a `task_priority` is never above `task_priority::max()`.
- A priority is no longer a reason for `idfxx::errc::invalid_arg` from `make()`, the constructor,
  `spawn()`, `try_spawn()` or `try_set_priority()`. A priority that is out of range cannot be made
  (see idfxx_core 2.0.0).
- `priority()` and `stack_high_water_mark()` return `std::optional`. They are empty when the task
  has been detached or has completed. In 3.x, they returned 0, which is also a valid value.

### idfxx_wifi 4.1.0 → 5.0.0

- These config fields are renamed:
  - `init_config::ampdu_rx_enable` to `ampdu_rx`
  - `init_config::ampdu_tx_enable` to `ampdu_tx`
  - `init_config::nvs_enable` to `nvs_storage`
  - `sta_config::rm_enabled` to `radio_measurement`
  - `sta_config::btm_enabled` to `bss_transition_management`
  - `sta_config::mbo_enabled` to `mbo`
  - `sta_config::ft_enabled` to `fast_transition`
  - `sta_config::owe_enabled` to `owe`
- `ftm_get_report()` and `try_ftm_get_report()` take `max_entries` as a `uint8_t`. In 4.x, they took
  a `size_t` and kept only its low 8 bits.
- `set_csi_config()` and `try_set_csi_config()` fail with `idfxx::errc::invalid_arg` for a field
  value that is out of range. In 4.x, the driver received the value and kept only its low bits.
- `ap_config::ssid_hidden` is a `bool`. In 4.x, it was a `uint8_t`.
- `set_country_code()` and `try_set_country_code()` fail with `idfxx::errc::invalid_arg` unless the
  country code has two or three characters. In 4.x, they did not check the length.

## v2026.12.06

### idfxx_task 2.0.1 → 3.0.0

- Without `CONFIG_COMPILER_CXX_EXCEPTIONS`, the `task` constructor, `task::spawn()` and
  `task::self::set_priority()` are not available. Create a task with `task::make()`, which returns
  `result<task>`, or with `task::try_spawn()`, which returns `result<void>`. Change the priority of
  the current task with `self::try_set_priority()`, which returns `result<void>`.
- A config value that is out of range fails with `idfxx::errc::invalid_arg`. The constructor and
  `spawn()` throw `std::system_error`, and `make()` and `try_spawn()` return the error. In 2.x,
  FreeRTOS received the value unchanged. These values are out of range:
  - A `priority` of `configMAX_PRIORITIES` or more.
  - A `stack_size` below `configMINIMAL_STACK_SIZE`, which grows with
    `CONFIG_FREERTOS_IDLE_TASK_STACKSIZE`.
  - A `core_affinity` of `core_1` when `CONFIG_FREERTOS_UNICORE` is set.
- `self::set_priority()` is no longer `noexcept`. It throws `std::system_error` with
  `idfxx::errc::invalid_arg` for a priority of `configMAX_PRIORITIES` or more.
  `task::try_set_priority()` returns that error for such a priority.

## v2026.11.18

### idfxx_gfx 2.0.0 → 3.0.0

- The `canvas(surface, x, y)` constructor is removed. Use `canvas(surface, x, y, width, height)`,
  where `width` and `height` are the size of the drawing space, usually the frame or screen size.
  Pixels outside it are clipped. Passing `x + surface.width(), y + surface.height()` gives the same
  `width()` and `height()` as before.
- The canvas passed to a `render_banded` callback reports the whole frame's size in every band. In
  2.x its `height()` was the bottom of the current band. Because of this, layout anchored to the
  bottom edge, and `gfx::rotated` views of the canvas, were drawn in the wrong place. Remove any
  code that worked around the per-band `height()`.
- Drawing positions are `int`: the x and y of rectangles, lines, text and text boxes, the canvas
  origin, and `canvas::window`. Sizes (`width`, `height`, `length`) stay `size_t`, and `size_t`
  arguments still convert, so most calls compile unchanged. Code that stores positions in `size_t`
  may want `int`, so that a position can be negative and a drawing can be partly off the top or left
  edge. In 2.x, a position computed with `size_t` arithmetic that wraps below zero (such as `x - 10`
  with `x < 10`) was a huge value, so the drawing was clipped away. Now the value converts to the
  negative position, and the drawing is done at that position.

### idfxx_http_client 2.0.0 → 3.0.0

- `write()` returns nothing and `try_write()` returns `result<void>`. In 2.x, both returned the
  number of bytes written. A partial write fails with `client::errc::write_data`, and data longer
  than `INT_MAX` bytes fails with `idfxx::errc::invalid_arg`. Drop any use of the return value.
- `event_data::data` is an `idfxx::byte_view`, so its elements are `std::byte`. Use
  `std::to_integer<uint8_t>()` where you need a number, or convert it to
  `std::span<const uint8_t>`.

### idfxx_http_server 2.0.0 → 3.0.0

- Request body reads are renamed: `recv()` is `read()`, `try_recv()` is `try_read()`, `recv_body()`
  is `read_body()` and `try_recv_body()` is `try_read_body()`. Byte buffers are `idfxx::byte_span`.
  The `std::span<char>` overloads remain.
- A body that the client does not send in full fails with `server::errc::invalid_request`. In 2.x,
  `recv()` returned 0 and `recv_body()` returned the bytes received so far. `read()` returns 0 once
  `content_length()` bytes have been read, and `read_body()` returns only the bytes not yet read.
- `read()` and `read_body()` do not count body bytes that are read through `idf_handle()` with
  `httpd_req_recv()`. They then fail with `server::errc::invalid_request` at the end of the body.
  Read each body through one or the other.
- `set_status(std::string_view)`, `set_content_type()` and `set_header()` throw on failure and are
  available only with `CONFIG_COMPILER_CXX_EXCEPTIONS`. Result-based code calls
  `try_set_status()`, `try_set_content_type()` and `try_set_header()`, which return
  `result<void>`. `set_status(int)` is unchanged.
- Response text containing CR, LF or NUL, and a header name that isn't a valid HTTP token, fail with
  `idfxx::errc::invalid_arg`.
- Setting more than `server::config::max_resp_headers` headers (8 by default) fails with
  `server::errc::resp_header`. In 2.x, the extra headers were dropped silently. Raise
  `max_resp_headers` if a handler sets more.
- An empty `send_chunk()` no longer ends a chunked response. Call `end_chunked()` to finish it.
- `request::ws_frame::data` is an `idfxx::byte_view`, and `ws_frame_reader::read()` takes and
  returns an `idfxx::byte_span`, so frame bytes are `std::byte`. Compare against `std::byte{...}`
  or use `std::to_integer<uint8_t>()`. `ws_recv()` takes a `byte_span` and `ws_send_binary()` takes
  a `byte_view`.
- Destroying a server, or move-assigning over a running one, waits for running handlers and
  callbacks to return.
- idfxx_https_server 4.0.0 servers use the same request API, so these steps apply to their
  handlers too.

### idfxx_i2c 2.0.0 → 3.0.0

- Register addresses are one byte by default. In 2.x the register methods always sent two register
  address bytes. Devices that relied on that must set
  `register_address = idfxx::i2c::register_address_size::two_bytes`. The `(high, low)` register
  overloads are replaced by a single `uint16_t` register. In one-byte mode, a register above 0xFF
  fails with `idfxx::errc::invalid_arg`.
- `read_register()` sends the register address and reads back in one transaction with a repeated
  START. In 2.x it wrote the address, sent a STOP, waited 20 ms, then read. Devices that need a STOP
  or a conversion delay between the two should use `transmit()` then `receive()`.
- `write_registers()` no longer waits 4 ms between registers. Devices with a write cycle, such as
  EEPROMs, need the caller to wait or poll between writes.
- Failed transfers are no longer reported as `idfxx::errc::invalid_arg`. A NACK, a bus timeout or a
  transfer that doesn't finish in time fails with `idfxx::errc::invalid_response`. Other driver
  errors are returned unchanged.
- Construction and probe errors from the driver are now returned unchanged instead of being
  reported as `idfxx::errc::invalid_arg`. For example, a port that's already in use fails with
  `idfxx::errc::invalid_state`.
- Each transfer and probe waits for the bus lock for at most its timeout, then fails with
  `idfxx::errc::timeout`. In 2.x, it waited indefinitely. Holding the bus with `std::lock_guard`
  for longer than another task's timeout makes that task's transfers fail.
- Asynchronous transfers were removed. `master_bus::config::trans_queue_depth`, `wait_all_done()`
  and `register_event_callbacks()` no longer exist. Every transfer finishes before the call returns.
- Byte buffers are `idfxx::byte_view` (writes) and `idfxx::byte_span` (reads), so `std::byte` and
  `uint8_t` buffers both work. Pointer-and-length overloads are removed. Pass `{ptr, len}` instead.
  You can pass literal bytes directly, as in `dev.transmit({0x01, 0x02})`.
- `receive(size)` and `read_register(reg, size)` no longer return a `std::vector`. Read into your
  own buffer with `receive(buf)` / `read_register(reg, buf)`, or use `receive<N>()` /
  `read_register<N>(reg)` for a `std::array<uint8_t, N>`.
- `transmit()` of several buffers takes a `std::span<const idfxx::byte_view>` instead of a span of
  `std::span<const uint8_t>`.
- `operation::write_data` / `read_data` are `byte_view` / `byte_span`.
- A null buffer with a nonzero size is a precondition violation rather than an
  `idfxx::errc::invalid_arg` error.

### idfxx_lcd 3.0.0 → 4.0.0

- `draw_bitmap()` and `try_draw_bitmap()` take the pixel data as an `idfxx::byte_view` instead of a
  `const void*`. Pass bytes, as in `std::as_bytes(std::span{pixels})`.
- The data must be exactly the size of the region in the panel's pixel format, or the draw fails
  with `idfxx::errc::invalid_size`. An empty or inverted region fails with
  `idfxx::errc::invalid_arg`.
- Writing a framebuffer whose pixel format doesn't match the panel fails with
  `idfxx::errc::invalid_size`. For example, writing an RGB565 framebuffer to an ILI9341 configured
  for 18-bit color fails. Writing a mono framebuffer while the axes are swapped fails with
  `idfxx::errc::invalid_state`.
- Panel drivers: the protected `panel` constructors are replaced by
  `panel(width, height, bits_per_pixel, queued_io = nullptr)`, and `do_draw_bitmap()` takes a
  `byte_view`. It is called only for a valid region with correctly sized data.

### idfxx_nvs 1.1.0 → 2.0.0

- `set_blob(key, const void* data, size_t length)` is removed. Pass a `byte_view` as
  `set_blob(key, {ptr, len})`, or pass a trivially copyable value directly with
  `set_blob(key, value)`.
- `get_blob(key)` returns `std::vector<std::byte>` instead of `std::vector<uint8_t>`. Use
  `std::to_integer<uint8_t>()` where you need numbers, read into your own buffer with
  `get_blob(key, buf)` (which returns the length), or read a value with `get_blob<T>(key)`.
- `get_blob(key, buf)` with a buffer smaller than the blob fails with `idfxx::errc::invalid_size`.
  `get_blob<T>(key)` fails with the same error unless the blob is exactly `sizeof(T)` bytes.
- `nvs::flash::secure_config::eky` and `tky` are `std::array<std::byte, 32>`.
- Blobs stored by 1.x read back unchanged.

### idfxx_ota 1.1.0 → 2.0.0

- `update::write(const void*, size_t)` and `write_with_offset(offset, const void*, size_t)` are
  removed, with their `try_` forms. Pass `{ptr, len}`. A `char` buffer, such as one filled by an
  HTTP read, needs `{static_cast<const void*>(buf), len}` or `std::as_bytes(std::span{buf, len})`.
- `app_description::app_elf_sha256()` returns a `std::array<std::byte, 32>` instead of a
  `std::span<const uint8_t, 32>`.

### idfxx_partition 1.1.0 → 2.0.0

- The pointer-and-length `read()`, `write()`, `read_raw()` and `write_raw()` overloads are removed,
  with their `try_` forms. Pass `{ptr, len}`, or view an object's bytes, as in
  `part.read(offset, std::as_writable_bytes(std::span{&header, 1}))`.
- `sha256()` returns `std::array<std::byte, 32>` instead of `std::array<uint8_t, 32>`.

### idfxx_radio 2.0.0 → 3.0.0

- Transceiver implementations: `do_start_transmit()` takes an `idfxx::byte_view`, and
  `do_start_receive()` and `do_read_received()` take an `idfxx::byte_span`. Update the overrides.
  Overrides with the old `std::span` parameters no longer override anything.

### idfxx_spi 2.0.0 → 3.0.0

- `transaction::length` and `rx_length` are `std::optional<size_t>`. Leave them unset to derive
  them from the buffers. In 2.x, a `length` left at 0 was sent as 0 bits. Code that reads them must
  dereference them.
- An explicit `rx_length` of 0 on a full-duplex device fails with `idfxx::errc::invalid_arg`. In
  2.x, it meant the same as `length`. Leave it unset instead.
- `trans_flags::use_txdata` and `use_rxdata` are removed. Pass the data in `tx_buffer` and
  `rx_buffer`.
- `receive(size)` and `polling_receive(size)` no longer return a `std::vector`. Read into your own
  buffer, or use `receive<N>()` / `polling_receive<N>()` for a `std::array<uint8_t, N>`.
- Buffers, including `transaction::tx_buffer` and `rx_buffer`, are `idfxx::byte_view` /
  `idfxx::byte_span`, so `std::byte` and `uint8_t` buffers both work. You can pass literal bytes
  directly, as in `dev.transmit({0x01, 0x02})`.

### idfxx_wifi 3.0.0 → 4.0.0

- `connect_sta()` and `try_connect_sta()` make the station the only role. This stops a running AP.
  In 3.x, they added the station to the current roles. For AP+STA, call
  `set_roles(role::sta | role::ap)`, `set_ap_config()`, `set_sta_config()` and `start()`, then the
  new `connect(timeout)`.
- `set_vendor_ie()` takes the whole vendor element as an `idfxx::byte_view` instead of a
  `const void*`. The element is the element ID `0xDD`, the length, the OUI, the OUI type, then the
  payload. A malformed element fails with `idfxx::errc::invalid_arg`. To remove an element, pass
  `{}`.
- A `vendor_ie_cb` callback receives the whole element as an `idfxx::byte_view` instead of a
  `const vendor_ie_data_t*`. The element has the layout that `set_vendor_ie()` takes. The view is
  valid only during the callback. The payload is `ie.subspan(6)`.

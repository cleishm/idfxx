# idfxx_rmt

Pulse-train transmission and reception with the ESP32 RMT peripheral, with type-safe C++23
interfaces.

[API documentation](https://cleishm.github.io/idfxx/group__idfxx__rmt.html)

## Features

- TX channels (`rmt::tx_channel`) send symbols on a pin. RX channels (`rmt::rx_channel`) record
  the pulses on a pin as symbols.
- Symbols with typed levels and durations (`rmt::symbol`, `rmt::level`, `rmt::ticks`). A symbol
  has the layout of ESP-IDF's `rmt_symbol_word_t`.
- `rmt::to_ticks()` converts a constant duration to ticks when the code is compiled, and rejects a
  duration that does not fit or is not a whole number of ticks.
- Encoders turn data into symbols:
  - `rmt::bytes_encoder` sends each bit of the data as one of two symbols.
  - `rmt::copy_encoder` copies symbols.
  - `rmt::simple_encoder` calls a function that writes symbols through a `rmt::symbol_writer`.
  - A custom encoder derives from `rmt::encoder` and combines other encoders.
- Blocking calls (`transmit`, `receive`), and calls that return a transfer while the hardware runs
  (`start_transmit`, `start_receive`)
- A queue of transmissions on each TX channel, with one transfer for each transmission
- Transmissions that repeat a set number of times, or until the transfer stops them
  (`rmt::loop_forever`)
- Carriers on TX channels, and carrier removal on RX channels (not on the ESP32)
- `rmt::sync_group` starts the transmissions of several TX channels at the same time (not on the
  ESP32)
- DMA (ESP32-S3), power down in light sleep (ESP32-C6 and ESP32-H2) and a choice of clock source
- Dual error handling: exception-based and `result`-based (`try_*`) APIs

## Requirements

- ESP-IDF 5.5 or later
- C++23 compiler support
- A chip with the RMT peripheral. The ESP32-C2 and ESP32-C61 do not have it.
- Components: `idfxx_core`, `idfxx_gpio`, `idfxx_hw_support`, `quanta` (plus ESP-IDF
  `esp_driver_rmt`)

## Installation

### ESP-IDF Component Manager

Add to your project's `idf_component.yml`:

```yaml
dependencies:
  cleishm/idfxx_rmt: "^1.0.0"
```

## Usage

### Exception-based

```cpp
#include <idfxx/rmt>

using namespace std::chrono_literals;
using namespace quanta::frequency_literals;
using idfxx::rmt::level;
using idfxx::rmt::symbol;
using idfxx::rmt::to_ticks;

// WS2812 timing at 10 MHz (1 tick = 100 ns), checked when the code is compiled.
constexpr auto resolution = 10_MHz;
constexpr auto short_pulse = to_ticks(300ns, resolution);
constexpr auto long_pulse = to_ticks(900ns, resolution);

idfxx::rmt::tx_channel tx({.pin = idfxx::gpio_8, .resolution = resolution});
idfxx::rmt::bytes_encoder ws2812({
    .bit0 = symbol{level::high, short_pulse, level::low, long_pulse},
    .bit1 = symbol{level::high, long_pulse, level::low, short_pulse},
});

std::array<uint8_t, 3> green_red_blue{0x10, 0x00, 0x00};
tx.transmit(ws2812, green_red_blue); // returns when the transmission is complete
```

Receive a signal, with the reception started before the signal starts:

```cpp
idfxx::rmt::rx_channel rx({.pin = idfxx::gpio_5, .resolution = 1_MHz});

std::array<idfxx::rmt::symbol, 64> buffer;
auto transfer = rx.start_receive(buffer, {.min_pulse = 1us, .idle_threshold = 10ms});
send_request(); // the app's own code
for (const auto& s : transfer.wait_for(100ms)) {
    std::chrono::nanoseconds high = rx.to_duration(s.duration0());
    // ...
}
```

Repeat a pattern until the transfer stops it:

```cpp
std::array<symbol, 1> square{{
    symbol{level::high, idfxx::rmt::ticks{500}, level::low, idfxx::rmt::ticks{500}},
}};
auto blink = tx.start_transmit(square, idfxx::rmt::loop_forever);
// ...
blink.stop(); // or let the transfer go out of scope
```

### Result-based

```cpp
auto tx = idfxx::rmt::tx_channel::make({.pin = idfxx::gpio_8, .resolution = 10_MHz});
if (!tx) { /* tx.error() */ }

auto enc = idfxx::rmt::bytes_encoder::make({.bit0 = bit0, .bit1 = bit1});
if (!enc) { /* enc.error() */ }

if (auto r = tx->try_transmit(*enc, data); !r) { /* r.error() */ }

auto t = tx->try_start_transmit(*enc, data);
if (!t) { /* t.error() */ }
if (auto r = t->try_wait_for(100ms); !r) { /* idfxx::errc::timeout or std::errc::operation_canceled */ }
```

## API Overview

### Symbols

| Item | Description |
| ---- | ----------- |
| `symbol{level0, duration0, level1, duration1}` | Two pulses, each a level and a duration in ticks. |
| `ticks{n}` / `ticks::make(n)` | A 15-bit duration in ticks, checked when the code is compiled or when it runs. |
| `to_ticks(duration, resolution)` | Converts a constant duration to ticks when the code is compiled. |
| `symbol_writer` | The free space of a channel's memory, for a `simple_encoder` function. |

### `idfxx::rmt::tx_channel`

| Method | Description |
| ------ | ----------- |
| `tx_channel(config)` / `make(config)` | Create the channel and enable it. |
| `transmit(enc, data[, options])` / `try_transmit(...)` | Send data and wait until the transmission is complete. |
| `transmit(symbols[, options])` / `try_transmit(...)` | Send symbols with the channel's own copy encoder. |
| `start_transmit(...)` / `try_start_transmit(...)` | Queue a transmission and return its `transfer`. |
| `start_transmit(..., loop_forever)` | Repeat a transmission until its transfer stops it. |
| `to_ticks(duration)` / `try_to_ticks(duration)` | Convert a duration to ticks of the channel's resolution. |
| `enable()` / `disable()` | Enable the channel, or stop it and release its power management lock. |
| `set_carrier(carrier or nullopt)` | Add a carrier to the signal, or remove it. |
| `switch_gpio(pin[, invert])` | Move the output to another pin while the channel is disabled. |
| `pin()` / `resolution()` / `enabled()` | Accessors. |

`config` fields:

- `pin`, `resolution`: required.
- `clk_source`: default `clk_source::default_source`. The other sources depend on the target.
- `mem_block_symbols`: default one memory block (`SOC_RMT_MEM_WORDS_PER_CHANNEL`).
- `queue_depth`: default 4, the number of transmissions that the channel holds, including the one in
  progress.
- `invert`: default false.
- `dma` (targets with RMT DMA), `allow_power_down` (targets with RMT sleep retention): default
  false.
- `intr_level`: an `idfxx::intr_level` from `level_1` to `level_3`. Default `std::nullopt`, so
  that the driver chooses. Give the channels that exist at the same time the same level. An RX
  channel that uses DMA ignores it.
- `initial_level` (ESP-IDF 5.5.2 or later): default `level::low`.

`transmit_options` fields: `end_level` (default `level::low`) and `loop_count` (default 1, targets
with a TX loop count).

`tx_channel::transfer` has `done()`, `wait()` / `try_wait()`, `wait_for(timeout)` /
`try_wait_for(timeout)` and, for a `loop_forever` transmission, `stop()` / `try_stop()`.

### `idfxx::rmt::rx_channel`

| Method | Description |
| ------ | ----------- |
| `rx_channel(config)` / `make(config)` | Create the channel and enable it. |
| `receive(buffer, options, timeout)` / `try_receive(...)` | Receive symbols, and wait until the reception ends. |
| `start_receive(buffer, options)` / `try_start_receive(...)` | Start a reception and return its `transfer`. |
| `to_duration<D>(ticks)` / `try_to_duration<D>(ticks)` | Convert ticks of the channel's resolution to a duration. |
| `enable()` / `disable()` | Enable the channel, or stop it and release its power management lock. |
| `set_carrier(carrier or nullopt)` | Remove a carrier from the signal (not on the ESP32). |
| `pin()` / `resolution()` / `enabled()` | Accessors. |

`receive_options` fields: `min_pulse` (pulses shorter than this are ignored, default 0 for no
filter) and `idle_threshold` (required: a level that lasts longer ends the reception).

`rx_channel::transfer` has `done()`, `wait()` / `try_wait()`, `wait_for(timeout)` /
`try_wait_for(timeout)` and `stop()` / `try_stop()`.

### Encoders

| Type | Description |
| ---- | ----------- |
| `bytes_encoder({.bit0, .bit1, .msb_first})` | Each bit of the data as one of two symbols. |
| `copy_encoder()` | The data is an array of symbols. |
| `simple_encoder(fn[, config])` | A function writes the symbols. |
| `encoder` | The base of a custom encoder: override `do_encode()` and `do_reset()`. |

### `idfxx::rmt::sync_group`

| Method | Description |
| ------ | ----------- |
| `sync_group({tx_a, tx_b})` / `make(...)` | Start the transmissions of the channels together. |
| `reset()` / `try_reset()` | Prepare the group for the next transmissions. |

## Error Handling

- `errc::invalid_arg`:
  - an invalid configuration (pin, resolution, memory size, queue depth or interrupt level)
  - on ESP-IDF 6.0 and earlier, an `intr_level` that differs from the level of the channels that
    exist
  - with `CONFIG_RMT_TX_ISR_CACHE_SAFE`, transmission data that is not in internal RAM
  - empty data or an empty buffer, or a loop count of 0
  - a carrier with a frequency that is not positive or a duty cycle that is not between 0 and 1
  - a duration that does not convert to ticks, or ticks that do not convert to the requested
    duration type
  - receive options that are out of range
- `errc::invalid_state`:
  - a transmission or reception on a disabled channel
  - a second reception while one runs
  - a transmission while a `loop_forever` transmission has not been stopped
  - `switch_gpio` on an enabled channel
  - `stop()` on a transfer that was not started with `loop_forever`
  - a channel that uses a different clock source than the channels before it
- `std::errc::operation_canceled`: the transfer was canceled. The transfer has ended.
  - a transmission that `disable()` or `stop()` canceled, or whose transfer was destroyed while the
    channel was disabled. It may not have been sent in full.
  - a reception that `disable()` or `stop()` canceled. It may not have been received in full.
- `errc::not_found`: no free channel, DMA channel or sync controller, or no free interrupt at the
  `intr_level`.
- `errc::timeout`: a transfer or reception did not end in time.

## Important Notes

- **QEMU does not run the RMT peripheral.** Channels can be created there, but transmissions and
  receptions never end.
- **The data, the buffer and the encoder must outlive the transfer.** Destroying a TX transfer
  waits for the transmission, or stops it for `loop_forever`. Destroying an RX transfer stops the
  reception.
- **All channels share one clock source.** Create every channel with the same `clk_source`.
- **The driver rounds the resolution.** Pick a resolution that divides the clock source's frequency
  exactly, such as 1 MHz or 10 MHz from an 80 MHz source. `resolution()` returns the real rate, and
  the channel's `to_ticks()` and `to_duration()` use it. With a rounded rate, most durations are not
  a whole number of ticks, and these conversions fail with `invalid_arg`.
- **Encoders run in an interrupt handler.** They must not block or throw. With
  `CONFIG_RMT_TX_ISR_CACHE_SAFE`, only `bytes_encoder` and `copy_encoder` can be used.
- **One encoder encodes one transmission at a time.** The transmissions that one channel queues
  can share an encoder. The channels of a sync group need one encoder each.
- **`disable()` stops only the transmission in progress.** That transmission ends with
  `std::errc::operation_canceled`. The transfer has ended. It may not have been sent in full. The
  queued transmissions stay in the queue and start when the channel is enabled again. Until then,
  a wait for one of them without a timeout does not return. Destroying the transfer of a queued
  transmission on a disabled channel cancels it at once.
- **ESP-IDF 5.5.0 and 5.5.1 stop a running transmission slowly.** In those versions, `disable()` of
  a TX channel waits for the transmission in progress to end, in a critical section, on every
  target. With DMA, it can hang. ESP-IDF 5.5.2 fixes this.
- **A channel and its transfers belong to one task.** Call their methods from one task at a time.
  Only a transfer's `done()` and wait functions may be called from another task.
- **A `loop_forever` transmission must be the last one in the queue.** No other transmission can
  start until it stops. All of its symbols must fit in the channel's memory, with one slot to
  spare. The same applies to a loop count of more than 1.
- **Received symbols with DMA can start after the start of the buffer.** Use the span that
  `receive()`, `wait()` or `wait_for()` returns, not the buffer.
- **A full RX buffer does not end a reception.** The channel drops the symbols that do not fit, and
  the reception ends at the idle threshold. On the ESP32 and ESP32-S2 (no RX ping-pong), a reception
  also holds at most the symbols that fit in the channel's memory.
- **With `CONFIG_RMT_TX_ISR_CACHE_SAFE`, transmission data must be in internal RAM.** With it or
  `CONFIG_RMT_RX_ISR_CACHE_SAFE`, the interrupt handlers use no memory on the stack of a task that
  waits for a transfer or calls the blocking `transmit()` or `receive()`. The task's stack can be in
  PSRAM.
- **`initial_level` needs ESP-IDF 5.5.2.** ESP-IDF 5.5.0 and 5.5.1 start the output low.
- **Capability macros.** `IDFXX_RMT_SUPPORTS_SYNC_GROUP` and `IDFXX_RMT_SUPPORTS_RX_CARRIER` are 1
  when the target has `sync_group` and RX carrier removal. Test them with `#if`.

## License

Apache-2.0

# idfxx_radio

Abstract LoRa radio transceiver interface and shared types.

📚 **[Full API Documentation](https://cleishm.github.io/idfxx/group__idfxx__radio.html)**

## Features

- Abstract `idfxx::radio::lora_transceiver` base class. Drivers for any LoRa chip (such as SX126x,
  SX127x and LR1110) implement this single interface, so application code can target any of them.
- Modulation-agnostic core: frequency, output power, sync word, transmit, receive, and RSSI are set
  through the base class. LoRa modulation and packet framing are set through `set_modulation` and
  `set_packet_params`.
- Semantic LoRa types (spreading factor, bandwidth, coding rate, ramp time, packet parameters) that
  map to each chip's own register encoding.
- Automatic low-data-rate optimization, selected from the spreading factor and the bandwidth, with
  an explicit setting for a peer that differs.
- Chip-agnostic event base for `tx_done`, `rx_done`, `crc_error`, `cad_done`, and
  `preamble_detected`.
- Three coordinated API styles for every concrete driver: blocking calls, future-based one-shot
  operations, and event-loop dispatch for packet streams.
- One-shot async operations (`start_transmit`, single-shot `start_receive(buffer)`,
  `start_channel_scan`) return an `idfxx::future`. Code can wait for completion without configuring
  an event loop.
- Low-power operation: duty-cycled listening (`start_listening(rx, sleep)`) and channel-activity
  detection (`scan_channel` / `start_channel_scan`) for listen-before-talk.
- Reception progress (`reception_state`): the application can check whether a packet is arriving
  before it changes the mode of the radio.
- Time of reception (`rx_info::received_at`): the time at which a packet ended, on
  `std::chrono::steady_clock`.
- `constexpr` `time_on_air` helper (`<idfxx/radio/airtime>`) for sizing timeouts and scheduling
  without accessing hardware. The result is exact for every spreading factor, SF5 to SF12.
- `constexpr` `rx_duty_cycle_for` helper (`<idfxx/radio/duty_cycle>`) that computes listen/sleep
  windows that are guaranteed to detect packets for a given modulation and sender preamble length,
  with automatic fallback to continuous receive.

## Requirements

- ESP-IDF 5.5 or later
- C++23 compiler
- `idfxx_core` (error handling)
- `idfxx_event` (event loop and event base)
- `quanta` (typed frequency, power and signal quantities)

## Installation

### ESP-IDF Component Manager

Add to your project's `idf_component.yml`:

```yaml
dependencies:
  cleishm/idfxx_radio:
    version: "^4.0.0"
```

Or add `idfxx_radio` to the `REQUIRES` list in your component's `CMakeLists.txt`.

This component is rarely used on its own. Depend on a concrete driver such as `idfxx_radio_sx126x`
instead. The driver depends on `idfxx_radio`, so `idfxx_radio` is added automatically.

## Usage

`idfxx_radio` defines no concrete radio. It is an interface. Application code that communicates with
*any* LoRa radio receives an `idfxx::radio::lora_transceiver&`.

Construct a concrete driver (e.g. `idfxx::radio::sx126x`) and pass it where a `lora_transceiver&` is
expected. See `idfxx_radio_sx126x` for a working example.

### Basic Example

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled:

```cpp
#include <idfxx/radio/lora_transceiver>

#include <array>

void send_one(idfxx::radio::lora_transceiver& radio) {
    radio.set_modulation({
        .sf = idfxx::radio::spreading_factor::sf9,
        .bw = idfxx::radio::bandwidth::bw_125,
        .cr = idfxx::radio::coding_rate::cr_4_5,
    });

    std::array<uint8_t, 4> payload = {'p', 'i', 'n', 'g'};
    radio.transmit(payload);  // timeout computed from the packet's air-time
}
```

### Result-based API

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is *not* enabled, the result-based API must be used:

```cpp
#include <idfxx/radio/lora_transceiver>

#include <array>

idfxx::result<void> send_one(idfxx::radio::lora_transceiver& radio) {
    auto configured = radio.try_set_modulation({
        .sf = idfxx::radio::spreading_factor::sf9,
        .bw = idfxx::radio::bandwidth::bw_125,
        .cr = idfxx::radio::coding_rate::cr_4_5,
    });
    if (!configured) {
        return configured;
    }

    std::array<uint8_t, 4> payload = {'p', 'i', 'n', 'g'};
    return radio.try_transmit(payload);  // timeout computed from the packet's air-time
}
```

### Future-based async operations

One-shot operations return an `idfxx::future` that completes with the operation's result. No event
loop is required:

```cpp
auto tx = radio.start_transmit(payload);
// ... other work while the packet is on the air ...
tx.wait_for(std::chrono::seconds{2});  // throws errc::timeout if not done

std::array<uint8_t, 256> buf;
auto rx = radio.start_receive(buf);    // single-shot: one packet into buf
auto info = rx.wait();                 // rx_info once it arrives
```

The buffer passed to single-shot `start_receive` must stay valid until the future completes (or the
operation is canceled with `standby()`/`sleep()`). Dropping a future without waiting is safe. The
operation continues, and its completion event is still posted when an event loop is configured.

### Event-driven receive

Events are posted only when the concrete driver is given an event loop (see the driver's `config`).
Subscribe on that loop, then start continuous receive:

```cpp
loop.listener_add(idfxx::radio::rx_done,
    [&radio](const idfxx::radio::rx_info& info) {
        std::array<uint8_t, 256> buf;
        auto rx = radio.read_received(buf);
        // ... process rx.length bytes ...
    });

radio.start_listening();
```

### Low-power duty-cycled receive

Instead of listening continuously, the radio can alternate between short listen windows and sleep.
`rx_duty_cycle_for` computes windows that cannot miss a packet for the configured link. When the
link's parameters make duty-cycling infeasible, it returns `std::nullopt`. `start_listening` accepts
`std::nullopt` as "listen continuously":

```cpp
radio.set_modulation({.sf = idfxx::radio::spreading_factor::sf9});
radio.set_packet_params({.preamble_length = 100});
radio.start_listening(radio.rx_duty_cycle_for());
```

A `constexpr` free-function form (`rx_duty_cycle_for(mod, pkt, min_symbols, min_sleep)`
in `<idfxx/radio/duty_cycle>`) computes the same windows at compile time for a fixed link
configuration.

## API Overview

### `idfxx::radio::lora_transceiver` (abstract)

**Mode control:** `standby`, `sleep`, `current_mode`.

**Configuration:** `configure(lora_link)` applies the frequency, output power, modulation, packet
framing, and network in one call. `set_frequency`, `set_output_power`, `set_modulation`,
`set_packet_params`, and `set_sync_word` change them individually. They fail with
`errc::invalid_state` while an operation or a listen is in progress, so call `standby()` first.
`frequency()`, `output_power()`, `output_ramp()`, `modulation()`, `packet_params()` and `network()`
return the settings.

**Data path (blocking):** `transmit(data)` (timeout computed from the packet's air-time),
`transmit(data, timeout)`, `receive(buffer, timeout)`, `scan_channel()`, `channel_busy()`. The scans
wait at most the time of 17 symbols at the configured modulation plus `scan_guard_window`.

**Data path (async, future-based):** `start_transmit(data)` → `idfxx::future<void>`,
`start_receive(buffer)` (single-shot) → `idfxx::future<rx_info>`, `start_channel_scan()` →
`idfxx::future<cad_info>`.

**Data path (event-loop streams):** `start_listening()` (continuous), `start_listening(rx, sleep)` /
`start_listening(rx_duty_cycle)` (duty-cycled, also accepting `std::optional<rx_duty_cycle>` with
continuous fallback), paired with `read_received(buffer)`.

Payloads (`data`) are `idfxx::byte_view` and receive buffers are `idfxx::byte_span`, so any
contiguous `std::byte` or `uint8_t` buffer works. Pass text as `std::as_bytes(std::span{text})`. The
returned `rx_info::length` is the number of bytes written to the start of the buffer.

**Status:** `probe` (confirms the chip is present and answering), `last_packet_status`,
`current_rssi`, `reception_state` (how far the reception of an arriving packet has progressed:
`none`, `preamble` or `header`).

**Air-time:** `radio.time_on_air(payload_length)` returns the packet's on-air duration under the
configured link parameters. For compile-time use, call the `constexpr` free function
`time_on_air(mod, pkt, payload_length)` in `<idfxx/radio/airtime>`.

**Duty-cycle windows:** `radio.rx_duty_cycle_for()` returns listen/sleep windows for the configured
link parameters. The driver adds the oscillator start-up time that the chip needs on each wake (e.g.
TCXO start-up) to the minimum worthwhile sleep. For compile-time use, call the `constexpr` free
function `rx_duty_cycle_for(mod, pkt, min_symbols, min_sleep)` in
`<idfxx/radio/duty_cycle>`.
Both return `std::optional<rx_duty_cycle>`. They return `std::nullopt` when continuous receive is
required.

Every method has a result-returning `try_*` form. The exception-throwing forms above are inline
wrappers guarded by `CONFIG_COMPILER_CXX_EXCEPTIONS`.

### Types

- `spreading_factor` — `sf5` through `sf12`, encoded as the LoRa spec values.
- `bandwidth` — semantic enum (`bw_7_8` through `bw_500`) named by kHz.
- `coding_rate` — `cr_4_5` through `cr_4_8`.
- `header_type` — `variable` or `fixed`.
- `ramp_time` — semantic buckets (`us_10`, `us_40`, `us_200`, `us_800`, `us_3400`). Drivers map to
  the closest supported value.
- `chip_mode` — `sleep`, `stdby`, `tx`, `rx`, `cad`.
- `reception` — `none`, `preamble`, `header`.
- `lora_modulation`, `lora_packet_params` — packet/modulation config structs.
  `lora_modulation::is_low_data_rate_optimized()` returns the low-data-rate optimization in effect.
- `rx_duty_cycle` — listen/sleep windows for duty-cycled receive.
- `rx_info`, `cad_info`, `packet_status` — result payloads.

### Events

Defined in `<idfxx/radio/events>`:

- `tx_done`
- `rx_done` (carries `rx_info`)
- `crc_error`
- `cad_done` (carries `cad_info`)
- `preamble_detected`

## Error Handling

The interface uses `idfxx::result<T>` and `idfxx::errc` from `idfxx_core`. CRC errors are reported
as `errc::invalid_crc`. A received packet larger than the buffer supplied to
`receive`/`start_receive`/`read_received` is discarded, never truncated, and reported as
`errc::invalid_size`. Timed-out blocking operations return `errc::timeout`. Out-of-range parameters
(e.g. an unsupported output power for a particular chip variant) return `errc::invalid_arg`. A
future whose operation is canceled by a mode change (`standby`/`sleep`) before completing reports
`std::errc::operation_canceled`. `probe` reports `errc::not_found` when no chip answers.
`read_received` also reports `errc::not_found` when no packet is queued. Using a moved-from driver
object is undefined behavior.

## Important Notes

- `idfxx_radio` itself ships no register-level details: enum values are semantic, not chip-register
  encodings. Each driver translates internally.
- Single-shot `start_receive(buffer)`: the buffer must remain valid until the returned future
  completes or the operation is canceled (`standby`/`sleep`). The radio returns to standby after the
  packet. Transmit buffers are staged before `start_transmit` returns and need not outlive the call.
- Dropping a future before its operation completes is safe: the operation continues, and its
  completion is still observable through events when an event loop is configured.
- `lora_modulation::low_data_rate_optimize` is automatic by default: it is on when a symbol takes
  16.38 ms or longer. Both ends of a link must use the same setting. Set it to `true` or `false`
  when the other end does not use the setting that the automatic one selects.
- SF5 and SF6 need a preamble of at least 12 symbols. The default `preamble_length` is 8. By
  default, `rx_duty_cycle_for` makes the radio observe 12 symbols at SF5 and SF6, and 8 at other
  spreading factors.
- `rx_info::received_at` is the time at which the packet ended, on `std::chrono::steady_clock`. The
  driver records it in its interrupt handler, so it does not include the delays of the driver's task
  or of the event loop. Use it instead of `steady_clock::now()` in an `rx_done` handler when the
  timing of a packet matters. It is empty when the driver cannot tell when the packet ended.
- `reception_state` does not wake a sleeping chip and does not end a duty-cycled listen. Some chips
  (for example the SX126x) give no signal when a detected preamble is noise and no packet follows.
  The driver then returns the state to `none` after a time that depends on the packet params: for a
  variable-length header, the time of the preamble and the header. The documentation of each driver
  gives the time and when it applies. Limit how long you wait on `preamble`.
- The base interface intentionally omits chip-specific concerns such as TCXO configuration,
  IRQ-register bitfields, and CAD detection thresholds. Concrete drivers such as
  `idfxx::radio::sx126x` provide them.
- The sync word is selected semantically (`lora_network::public_network` /
  `lora_network::private_network`). Each driver maps the selection to its chip's native encoding.
  Raw chip-specific values are available through driver-specific overloads (e.g.
  `sx126x::set_sync_word(uint16_t)`).

## License

Apache License 2.0 - see [LICENSE](LICENSE) for details.

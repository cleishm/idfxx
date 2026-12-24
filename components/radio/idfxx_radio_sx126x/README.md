# idfxx_radio_sx126x

Semtech SX126x family LoRa radio driver — SX1261, SX1262, and SX1268.

📚 **[Full API Documentation](https://cleishm.github.io/idfxx/group__idfxx__radio.html)**

## Features

- One driver covers the SX1261, SX1262, and SX1268. A `chip_variant` enum selects the right
  power-amplifier configuration. Output power is validated against the variant's supported range
  (including the SX1261's special +15 dBm PA setting).
- Implements the chip-agnostic `idfxx::radio::lora_transceiver` interface from `idfxx_radio`, so
  application code, higher-layer protocols, and event listeners can target any LoRa chip.
- Three coordinated API styles:
  - Blocking: `transmit`/`receive`/`scan_channel`.
  - Future-based one-shot async: `start_transmit`, single-shot `start_receive(buffer)`, and
    `start_channel_scan`. Each returns an `idfxx::future`, and no event loop is required.
  - Event-loop dispatch for packet streams: continuous/duty-cycled `start_listening` with
    `read_received`.
- Low-power operation: duty-cycled listening (`start_listening(rx, sleep)`) and channel-activity
  detection for listen-before-talk.
- Optional TCXO control via DIO3, DIO2-as-RF-switch or external `rxen`/`txen` RF-switch GPIOs,
  configurable regulator (LDO / DC-DC), and CAD thresholds that follow the modulation or that you
  set.
- Wake-on-radio: a listen that continues while the host sleeps and leaves the packet in the chip
  (`leave_pending`), and a warm start that attaches to the chip after the wake.
- Reception progress (`reception_state()`) and the time at which each packet ended
  (`rx_info::received_at`).
- Low-level opcode access (`write_command`, `read_command`, `write_register`, `read_register`,
  `write_buffer`, `read_buffer`) and direct access to the chip's IRQ register, for
  advanced/diagnostic use.

## Requirements

- ESP-IDF 5.5 or later
- C++23 compiler
- `idfxx_core`, `idfxx_event` and `idfxx_task`
- `idfxx_radio` (provides the `radio::lora_transceiver` base class)
- `idfxx_spi` (SPI master bus driver)
- `idfxx_gpio` (BUSY / DIO1 / NRESET / CS pins)
- `quanta` (frequency, power and voltage types)
- An SPI bus with DMA, or with a maximum transfer size of at least 260 bytes

## Installation

### ESP-IDF Component Manager

Add to your project's `idf_component.yml`:

```yaml
dependencies:
  cleishm/idfxx_radio_sx126x:
    version: "^4.0.0"
```

Or add `idfxx_radio_sx126x` to the `REQUIRES` list in your component's `CMakeLists.txt`.

## Usage

### Basic Example (exception-based)

```cpp
#include <idfxx/gpio>
#include <idfxx/radio/sx126x>
#include <idfxx/spi/master>

using namespace quanta::electro_literals;
using namespace quanta::frequency_literals;
using namespace std::chrono_literals;

idfxx::gpio::install_isr_service();  // once, before the driver is constructed

idfxx::spi::master_bus bus(
    idfxx::spi::host_device::spi2,
    idfxx::spi::dma_chan::ch_auto,
    {
        .mosi = idfxx::gpio_11,
        .miso = idfxx::gpio_13,
        .sclk = idfxx::gpio_12,
    });

idfxx::radio::sx126x radio(bus, {
    .variant = idfxx::radio::sx126x::chip_variant::sx1262,
    .cs      = idfxx::gpio_10,
    .busy    = idfxx::gpio_18,
    .dio1    = idfxx::gpio_5,
    .nreset  = idfxx::gpio_7,
});

radio.configure({
    .frequency = 915_MHz,
    .output_power = 14_dBm,
    .modulation = {
        .sf = idfxx::radio::spreading_factor::sf9,
        .bw = idfxx::radio::bandwidth::bw_125,
        .cr = idfxx::radio::coding_rate::cr_4_5,
    },
});

std::array<uint8_t, 5> payload = {'h', 'e', 'l', 'l', 'o'};
radio.transmit(payload);  // timeout computed from the packet's air-time
```

### Future-based async operations

One-shot operations return an `idfxx::future` that completes with the operation's result. No event
loop is required:

```cpp
auto tx = radio.start_transmit(payload);
// ... other work while the packet is on the air ...
tx.wait_for(2s);                     // throws errc::timeout if not done

std::array<uint8_t, 256> buf;
auto rx = radio.start_receive(buf);  // single-shot: one packet into buf
auto info = rx.wait();               // rx_info once it arrives
```

The buffer passed to single-shot `start_receive` must stay valid until the future completes (or the
operation is canceled with `standby()`/`sleep()`, which completes outstanding futures with
`std::errc::operation_canceled`). Dropping a future without waiting is safe. The operation continues
and still posts its event when `config::loop` is set.

### Result-based API

```cpp
if (auto r = idfxx::gpio::try_install_isr_service(); !r) { /* handle */ }

auto bus = idfxx::spi::master_bus::make(
    idfxx::spi::host_device::spi2,
    idfxx::spi::dma_chan::ch_auto,
    { /* ... */ });
if (!bus) { /* handle */ }

auto radio = idfxx::radio::sx126x::make(*bus, {
    .variant = idfxx::radio::sx126x::chip_variant::sx1262,
    .cs      = idfxx::gpio_10,
    .busy    = idfxx::gpio_18,
    .dio1    = idfxx::gpio_5,
    .nreset  = idfxx::gpio_7,
});
if (!radio) { /* handle */ }

auto configured = radio->try_configure({
    .frequency = 915_MHz,
    .output_power = 14_dBm,
    .modulation = {.sf = idfxx::radio::spreading_factor::sf9},
});
if (!configured) { /* handle */ }

std::array<uint8_t, 5> payload = {'h', 'e', 'l', 'l', 'o'};
if (auto sent = radio->try_transmit(payload); !sent) { /* handle */ }
```

### Event-loop receive

Supply an event loop via `config::loop` (your own, or `event_loop::system()`). Then start continuous
receive and read each packet from the `rx_done` handler:

```cpp
loop.listener_add(idfxx::radio::rx_done,
    [&radio](const idfxx::radio::rx_info& info) {
        std::array<uint8_t, 256> buf;
        auto rx = radio.read_received(buf);
        // ...
    });

radio.start_listening();
```

The driver queues packets for `read_received` in a receive FIFO that holds 4 packets. When a fifth
packet arrives before the handler reads one, the driver drops the oldest packet. After a drop, the
`rx_info` of an `rx_done` event can describe an older packet than the one that `read_received`
returns, so use the `rx_info` that `read_received` returns.

If `config::loop` is left null, the radio still works in blocking mode. It drops events instead of
posting them.

## Examples

The `examples/` directory contains four standalone ESP-IDF projects that you can build and flash
directly:

- `transmit_beacon/` — periodically transmits `beacon NNNN`. Pair with `receive_log` on a second
  board.
- `receive_log/` — blocking single-shot receive loop, logs every packet with RSSI / SNR.
- `ping_pong/` — sends a counter back and forth between two boards. Both boards run the same
  firmware. The board that times out first becomes the initiator.
- `duty_cycle_listener/` — low-power duty-cycled receive driven from an event loop, with
  listen-before-talk beaconing. It calls `scan_channel`, then a non-blocking `start_transmit`, and
  waits on the transmit's future with a watchdog timeout based on `time_on_air`.

Each example assumes Heltec WiFi LoRa 32 V3 / LilyGo T3 pin layout and a TCXO on DIO3
(`config::tcxo`). To match your board, edit the `PIN_*` constants and the TCXO voltage at the top of
`main/main.cpp`. If your module uses a plain crystal, remove `config::tcxo` entirely.

## API Overview

### `idfxx::radio::sx126x` (inherits `idfxx::radio::lora_transceiver`)

**Construction:**
- `make(bus, config)` — result-based.
- `sx126x(bus, config)` — exception-based.
- A cold start fails with `errc::not_found` if no chip answers on the bus. The inherited `probe()`
  repeats the check at any later point (e.g. after a warm start).

**Variant:**
- `chip_variant::sx1261` (max +15 dBm), `chip_variant::sx1262` (max +22 dBm), `chip_variant::sx1268`
  (max +22 dBm, PA tuned for 410–810 MHz).
- `variant()` returns the configured variant.

**Inherited radio interface:** see `idfxx_radio`. On the SX126x, `reception_state()` follows the
chip's `preamble_detected` and `header_valid` IRQs. The call waits at most 0.5 ms for the chip to
finish an internal step. It can also wait while the driver reads a received packet from the chip. A
chip that stays busy longer is not receiving: it is in a sleep window of a duty-cycled listen,
starting its TCXO, or processing a command. The call then returns the state that the driver already
tracks, and it sends nothing to the chip. A frame that reaches the chip in a sleep window gets no
valid reply, and the driver discards such a reply. The chip gives no signal when a detected preamble
is noise and no packet follows:
- The driver times a detected preamble from the first read that finds it: at a DIO1 edge, at the
  worker poll (once a second), or in a `reception_state()` call. The state returns to `none` when no
  header follows within the time of the longest preamble, the sync word and start of frame (6.25
  symbols at SF5 and SF6, 4.25 at others), the 8 symbols of the header and 2 more symbols. With a
  fixed-length header, the time is that of the whole packet and 2 more symbols. The state changes at
  the first read of the chip after that time. A `reception_state()` call that finds the chip busy
  returns the state that the driver tracks.
- The longest preamble is the preamble length of the packet params, or `config::longest_preamble`
  if that is longer. The chip receives a preamble that is longer than the preamble length of its
  packet params. Set `config::longest_preamble` when the node listens with a shorter preamble
  length than the packets that it receives.
- After a warm start, the driver times a preamble only after `set_modulation`. Before then, in
  continuous receive, the
  state stays at `preamble` until the next packet ends or the radio starts a new receive.
- In a duty-cycled listen, the chip goes back to sleep when its listen timer ends. The state
  returns to `none` at the next worker poll (once a second) that finds the chip asleep.

**SX126x-specific API:**
- `standby(standby_clock::xosc)` — standby with the crystal oscillator running (faster TX/RX
  transitions than the inherited RC-oscillator `standby()`).
- `sleep(sleep_mode::cold)` — lowest-power sleep. The chip loses its configuration, and the driver
  restores all its settings on the next use. That call takes a few ms longer. Values that you wrote
  with `write_register` or `write_command` are lost. The inherited `sleep()` performs a warm sleep,
  in which the chip keeps its configuration.
- `start_listening(cycle, sx126x::leave_pending)` — duty-cycled listen for a host that is about to
  sleep. The driver leaves a received packet in the chip, with DIO1 high, for `adopt_pending()`.
  `cycle` can be the result of `rx_duty_cycle_for()`.
- `start_listening(sx126x::leave_pending)` — the same without sleep windows, for a preamble that is
  too short for a duty-cycled listen. The radio stops after its first packet. A packet with a
  corrupt header also raises DIO1, because it can stop the radio.
- `adopt_pending()` — move a packet that the chip received while no driver serviced it into the
  receive FIFO.
- `set_cad_params(p)` / `current_cad_params()` — number of symbols and detection thresholds of a
  channel scan. By default, a scan takes 2 symbols, and the thresholds follow the modulation. After
  a warm start, the chip keeps the values that it has until you set them.
- `set_sync_word(uint16_t)` — raw sync-word register value for non-standard networks (the inherited
  overload selects `lora_network` semantically). `sync_word()` returns the value.
- `device_error`, `device_errors()`, `clear_device_errors()` — oscillator, calibration and
  power-amplifier errors that the chip has recorded. A cold start logs a warning if there are any.
- `irq_flag`, `irq_status()`, `clear_irq_status(mask)` — direct access to the chip's IRQ register,
  for advanced/diagnostic use. The register holds every IRQ that the chip records, including IRQs
  that are not in `config::dio1_mask`.
- `write_command(opcode, params)` / `read_command(opcode, response)` /
  `write_register(addr, data)` / `read_register(addr, buffer)` / `write_buffer(offset, data)` /
  `read_buffer(offset, buffer)` — low-level opcode primitives. Writes take an `idfxx::byte_view`
  (command and register writes also take literal bytes, e.g.
  `write_register(0x0740, {0x34, 0x44})`). Reads fill the whole of an `idfxx::byte_span`. A buffer
  access transfers at most 256 bytes, the size of the chip's data buffer.
- `read_command<N>(opcode)` / `read_register<N>(addr)` — fixed-size reads returning
  `std::array<uint8_t, N>` (e.g. `read_command<2>(0x12)` for GetIrqStatus).
- `write_register(addr, value)` / `read_register(addr)` — single-register write and read of a
  `uint8_t` (e.g. `write_register(0x08AC, 0x96)`).
- `spi()` returns the underlying `spi::master_device&`.

## Configuration

`sx126x::config` fields:

| Field                  | Default                          | Notes                                                                                  |
| ---------------------- | -------------------------------- | -------------------------------------------------------------------------------------- |
| `variant`              | `sx1262`                         | Picks the PA table and max-power validation.                                           |
| `cs`, `busy`, `dio1`   | none                             | Required pins. SX126x has no DIO0.                                                     |
| `nreset`               | `gpio::nc()`                     | Active-low reset. Strongly recommended. `nc()` skips the hardware reset at construction. |
| `clock_speed`          | `10 MHz`                         | Datasheet maximum is 16 MHz.                                                           |
| `dio2_as_rf_switch`    | `true`                           | Matches most modules (Heltec, LilyGo, RAK).                                            |
| `rxen`, `txen`         | `gpio::nc()`                     | Optional external RF-switch control pins, driven to match TX / RX / idle and held through deep sleep. `nc()` if unused. |
| `tcxo`                 | `std::nullopt`                   | When set, DIO3 powers the TCXO (1.6 to 3.3 V, default 1.7 V, 5 ms startup) and the chip is calibrated. |
| `regulator`            | `regulator::ldo`                 | Universal safe choice. DC-DC requires board support.                                   |
| `rx_boost`             | `false`                          | Boosted-RX gain: better sensitivity, but higher receive current.                       |
| `busy_timeout`         | `100 ms`                         | Chip worst-case post-sleep wake is ~3.5 ms.                                            |
| `dio1_mask`            | `std::nullopt`                   | IRQ flags that raise DIO1. Unset = driver default (tx/rx done, preamble, CRC, CAD). The chip records every IRQ that the driver handles in either case. |
| `longest_preamble`     | `std::nullopt`                   | Longest preamble, in symbols, of a packet that the node receives. Unset = the preamble length of the packet params. Sets how long `reception_state()` stays at `preamble` without a header. |
| `warm_start`           | `false`                          | Attach to an already configured chip: no reset pulse, no configuration commands. The driver leaves the chip alone until the application uses it. |
| `loop`                 | `nullptr`                        | Event loop to post radio events on. `nullptr` disables event posting.                  |
| `worker_priority`      | `18`                             | High enough to keep up with PHY events.                                                |
| `worker_stack_size`    | `4096`                           | At least `configMINIMAL_STACK_SIZE`.                                                   |
| `worker_core`          | `std::nullopt`                   | Either core.                                                                           |

## Error Handling

Uses `idfxx::result<T>` / `idfxx::errc` from `idfxx_core`:

- `errc::timeout` — BUSY did not go low in time, or a blocking call timed out. A status call or a
  register access also fails with this error in a sleep window of a duty-cycled listen that is
  longer than `config::busy_timeout`.
- `errc::invalid_arg` — the frequency or output power is outside the variant's supported range, a
  listen window is shorter than 16 µs, a sleep window is shorter than 1016 µs plus the TCXO start-up
  time, a configuration value is out of range, the SPI bus cannot transfer 260 bytes, a low-level
  opcode frame is too long, or a buffer access is larger than the chip's 256-byte data buffer.
- `errc::invalid_state` — operation called in an incompatible state. For example, a setter was
  called during a transmit, a receive, a channel scan or a listen, or the GPIO ISR service is not
  installed.
- `errc::not_found` — no chip answered on the SPI bus (cold-start construction or `probe()`), or
  `read_received` found no packet queued.
- `errc::fail` — a received packet could not be read from the chip, and is lost.
- `errc::invalid_crc` — received packet failed its CRC check, or an error in its header ended the
  receive.
- `errc::invalid_size` — received packet was larger than the buffer supplied to
  `receive`/`start_receive`/`read_received`. It is discarded, not truncated.
- `std::errc::operation_canceled` — the future's operation was canceled by `standby()`/`sleep()`
  (or driver teardown) before it completed.

## Important Notes

- **GPIO ISR service must already be installed** before constructing the driver. Call
  `idfxx::gpio::install_isr_service()` once at startup. If you install it with `intr_flag::iram`,
  enable `CONFIG_GPIO_CTRL_FUNC_IN_IRAM` so that the driver's interrupt handler stays IRAM-safe.
- **Call `standby()` before you change a setting.** The chip takes its settings in standby. The
  setters fail with `errc::invalid_state` during a transmit, a receive, a channel scan or a listen.
- **SX1261 at +15 dBm**: the chip allows this power only above 400 MHz. At lower frequencies,
  `set_output_power` rejects it, and `set_frequency` lowers a power of +15 dBm to +14 dBm.
- The constructor performs these steps:
  1. It pulses NRESET and waits for BUSY low.
  2. When `config::tcxo` is set, it runs a full chip calibration.
  3. It applies a default LoRa configuration: the variant's `SetPaConfig` table, buffer base 0/0,
     `lora_modulation{}`, `lora_packet_params{}` and sync word `0x3444`.
  4. It writes the sync-word register and reads it back, to confirm that a chip is actually
     answering. Without this check, bring-up can succeed with nothing attached if the BUSY line is
     floating.

  `set_frequency` additionally runs an image calibration for the target band.
- `config::warm_start` skips the presence check and the rest of bring-up. Call `probe()` to run the
  check explicitly. In the wake-on-radio flow below, call it after `standby()`, because its SPI
  traffic would end an autonomous listen. Probing a sleeping chip wakes it and leaves it in standby.
- Events are only posted if you supply `config::loop` (your own loop or `event_loop::system()`).
  With no loop, blocking `transmit`/`receive` still work. Events are dropped.
- If the event queue is full, the driver keeps up to 8 events and posts them when the queue has
  space. After that, it drops the oldest event, and `rx_done` events last. With a `user_event_loop`,
  events also wait while a handler runs.
- `transmit`/`receive`/`start_transmit`/`start_receive`/`start_listening`/`scan_channel`/
  `start_channel_scan` form the single data path of an instance and must not be called concurrently.
  A second data-path call before the first completes returns `errc::invalid_state`.
- `start_transmit` returns once the transmission has started. Wait on the returned future for
  completion (a `tx_done` event is also posted when a loop is configured). The transmit has no
  built-in timeout. If a hardware fault prevents it from completing, the driver stays "busy". Wait
  on the future with `try_wait_for` and a timeout based on `time_on_air`, and call `standby()` to
  recover (the `duty_cycle_listener` example shows the pattern).
- The buffer passed to single-shot `start_receive(buffer)` must remain valid until its future
  completes or the operation is canceled (`standby()`/`sleep()`). Transmit payloads are staged
  on-chip before `start_transmit` returns.
- Pin allocation for ESP32-S3 modules with embedded flash/PSRAM must avoid GPIO 26–32 (flash/PSRAM
  lines) and GPIO 19/20 (USB).
- **Receive time**: `rx_info::received_at` is the time of the DIO1 interrupt that `rx_done` raised.
  It is empty when the driver cannot tell that `rx_done` alone raised a DIO1 edge. For example:
  - `rx_done` is not in `config::dio1_mask`.
  - The worker's 1 s poll found the packet, because the driver saw no DIO1 edge for it.
  - Another IRQ in `config::dio1_mask` held DIO1 high when the packet ended, so `rx_done` raised no
    edge. For example, the worker had not yet handled the `preamble_detected` IRQ of a short
    packet.
  - `adopt_pending()` moved the packet into the receive FIFO. The packet can be from before the
    current boot.
  - No `set_modulation` call has succeeded after a warm start. The driver uses the modulation to
    tell one packet from the next.
  - The time between the edge and the worker's read of the packet is longer than the shortest time
    on air of a packet of that length. A later packet could then have ended while `rx_done` was
    still set, and that packet raised no edge.
- The driver creates a worker task (default priority 18, 4 KB stack) that consumes DIO1
  notifications. Increase stack only if you observe overflow.
- For the SX1268 (high-power PA, sub-GHz, 410–810 MHz band), set `variant = chip_variant::sx1268`
  and a band-appropriate `set_frequency`.
- Register, opcode, and errata references throughout the source cite the Semtech SX1261/2 datasheet
  **DS_SX1261-2 rev. 2.2**. The low-level opcode methods
  (`write_command`/`write_register`/`write_buffer` and their `read` counterparts) are intended for
  use with that document.
- **Wake-on-radio across host deep sleep**:
  1. Route DIO1 to an RTC wake pin, and configure the host to wake on its high level.
  2. Start the listen with `start_listening(cycle, sx126x::leave_pending)`. From this call on, the
     driver leaves a received packet in the chip, with DIO1 high. Without `leave_pending`, the
     driver reads a packet that arrives before the deep sleep. The chip then stops listening, and
     DIO1 does not wake the host. If the call fails, do not put the host in deep sleep:
     `adopt_pending()` cannot tell a chip in sleep mode from a chip that listens.
  3. Call `read_received` until it reports `errc::not_found`, because a deep sleep loses the receive
     FIFO. Then do any last work and put the host in deep sleep. Destroy the driver first: with
     `leave_pending`, the destructor leaves the chip listening and holds the CS pin high, so that it
     does not float while the host sleeps. If a packet has arrived, the host wakes at once. If your
     code uses `esp_deep_sleep_try_to_start()` and the sleep is rejected, create the SPI bus again
     before the driver, because ESP-IDF can leave the pins of the bus turned off.
  4. After the wake, reconstruct the driver with `.nreset = gpio::nc(), .warm_start = true`.
  5. Call `adopt_pending()`. It moves the packet that the chip received while the host slept into
     the receive FIFO, where `read_received` returns it. If it finds no packet, the chip still
     listens: destroy the driver and put the host in deep sleep again. If it fails with
     `errc::invalid_crc`, the packet or its header was corrupt. If it fails with `errc::fail`, the
     packet could not be read. In both cases the listen has ended, as after a good packet.
     A corrupt header can end a duty-cycled listen without raising DIO1, so also wake the host by a
     timer from time to time.
  6. Now you can change settings or transmit. The first such call ends a listen that is still in
     progress. Call `standby()` only after `adopt_pending()`, because it discards a pending packet.
  7. After a packet, good or corrupt, or after `standby()`, the chip no longer listens. Before the
     next deep sleep, set the modulation and the packet params, and continue from step 2.

  During a duty-cycled `leave_pending` listen, only `rx_done` raises DIO1, whatever
  `config::dio1_mask` holds. As a result, the host wakes once per completed packet, and not for a
  preamble or a header error. The chip still records the preamble IRQ, so `reception_state()`
  reports a packet that is arriving while the host is awake.

  A warm-started driver reads no packet and posts no events until `adopt_pending()` finds a packet,
  or until the application changes a setting, starts an operation, or calls `standby()` or
  `sleep()`.

  A warm-started driver does not know whether the chip is listening, so `reception_state()` reports
  `reception::none` until the driver starts a receive. It also does not know the modulation and the
  packet params. Set both before the driver starts a receive or a transmit: every receive and
  transmit writes the packet params that the driver holds.

  If the host does not sleep, or returns from a light sleep, call `adopt_pending()` on the same
  driver. If it finds no packet, the chip keeps listening with `leave_pending`. `standby()`,
  `sleep()` or another `start_listening` call ends that listen.

  For a light sleep with DIO1 as an EXT0 or EXT1 wake pin, use a light-sleep call of `idfxx_sleep`
  1.2.0 or later. It makes DIO1 a digital GPIO again before it returns. After an automatic light
  sleep (`CONFIG_PM_ENABLE`) or `esp_light_sleep_start()`, the driver can miss the level of DIO1.

  The external `rxen`/`txen` pins need no extra steps. The driver holds them through the deep
  sleep, and the warm-started driver keeps their levels until its first mode change.
- **External RF-switch pins are held**: the driver holds `rxen` and `txen` at their levels in every
  mode except transmit, so that they keep their levels when the host enters deep sleep. To change
  a level, the driver writes the new level, releases the pin, and holds it again. On esp32,
  esp32s2, esp32s3 and esp32c3, the driver also calls `gpio::deep_sleep_hold_enable()` and does
  not disable it. That setting applies only to pads that are held. The destructor parks the switch
  and releases the pins, unless the chip listens with `leave_pending`. A hold stays in effect after
  a reset (a panic, `esp_restart()` or a wake from deep sleep). The pins keep their levels until a
  new driver is constructed, or until the application calls `hold_disable()` on them.

## License

Apache License 2.0 - see [LICENSE](LICENSE) for details.

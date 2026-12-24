# idfxx_spi

Type-safe SPI master bus driver for ESP32.

📚 **[Full API Documentation](https://cleishm.github.io/idfxx/group__idfxx__spi.html)**

## Features

- SPI bus lifecycle management
- Support for DMA transfers
- Byte-oriented device transfers from any `std::byte` or `uint8_t` buffer, plus literal byte lists
- Full-control, polling and asynchronous queued transactions

## Requirements

- ESP-IDF 5.5 or later
- C++23 compiler

## Installation

### ESP-IDF Component Manager

Add to your project's `idf_component.yml`:

```yaml
dependencies:
  cleishm/idfxx_spi:
    version: "^4.0.0"
```

Or add `idfxx_spi` to the `REQUIRES` list in your component's `CMakeLists.txt`.

## Usage

### Basic Example

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled:

```cpp
try {
    idfxx::spi::master_bus bus(
        idfxx::spi::host_device::spi2,
        idfxx::spi::dma_chan::ch_auto,
        idfxx::spi::bus_config{ /* ... */ }
    );

    // Use bus
    idfxx::log::info("SPI", "SPI bus initialized");

} catch (const std::system_error& e) {
    idfxx::log::error("SPI", "Failed to create bus: {}", e.what());
}
```

### Result-based API

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is *not* enabled, the result-based API must be used:

```cpp
#include <idfxx/spi/master>
#include <idfxx/log>

// Configure SPI bus
idfxx::spi::bus_config config{
    .mosi = idfxx::gpio_23,
    .miso = idfxx::gpio_19,
    .sclk = idfxx::gpio_18,
    .max_transfer_sz = 4096,
};

// Create SPI bus - returns idfxx::result<idfxx::spi::master_bus>
auto bus_result = idfxx::spi::master_bus::make(
    idfxx::spi::host_device::spi2,  // SPI host
    idfxx::spi::dma_chan::ch_auto,  // DMA channel (or dma_chan::disabled)
    std::move(config)               // Bus configuration. Using `std::move(...)` is not required, as the bus config
                                    // is copyable, but it is included here for consistency with other classes.
);

if (!bus_result) {
    idfxx::log::error("SPI", "Failed to create bus: {}", bus_result.error().message());
    return;
}
auto bus = std::move(*bus_result);

idfxx::log::info("SPI", "SPI bus initialized");
```

### With DMA

```cpp
idfxx::spi::master_bus bus(
    idfxx::spi::host_device::spi2,
    idfxx::spi::dma_chan::ch_auto,  // Automatic DMA channel selection
    idfxx::spi::bus_config{
        .mosi = idfxx::gpio_23,
        .miso = idfxx::gpio_19,
        .sclk = idfxx::gpio_18,
        .max_transfer_sz = 32768,  // Larger transfers with DMA
    }
);
```

### Without DMA

```cpp
idfxx::spi::master_bus bus(
    idfxx::spi::host_device::spi2,
    idfxx::spi::dma_chan::disabled,  // No DMA
    idfxx::spi::bus_config{ /* ... */ }
);
```

### Talking to a Device

```cpp
#include <idfxx/spi/master>

#include <array>
#include <mutex>
#include <vector>

using namespace quanta::frequency_literals;

idfxx::spi::master_device device(bus, {
    .mode = 0,
    .clock_speed = 10_MHz,
    .cs = idfxx::gpio_5,
});

{
    // Stop other tasks from using the device between the request and the read
    std::lock_guard lk(device);
    device.transmit({0x01, 0x80});      // literal command bytes
    auto status = device.receive<2>();  // std::array<uint8_t, 2>
}

std::array<uint8_t, 4> tx = {0x03, 0x00, 0x10, 0x00};
std::array<std::byte, 4> rx;
device.transfer(tx, rx);                // full-duplex; rx is filled completely
device.transfer({0x9F, 0, 0, 0}, rx);   // literal tx bytes

std::vector<uint8_t> block(256);
device.receive(block);                  // fills the whole buffer
```

### Integration with `idfxx_lcd`

The SPI bus is commonly used with LCD panels.

```cpp
#include <idfxx/spi/master>
#include <idfxx/panel_io>

// Create SPI bus
idfxx::spi::master_bus spi_bus(
    idfxx::spi::host_device::spi2,
    idfxx::spi::dma_chan::ch_auto,
    idfxx::spi::bus_config{ /* ... */ }
);

// Create panel I/O using the bus
idfxx::panel_io panel_io(
    spi_bus,              // Reference to bus
    idfxx::panel_io::spi_config{ /* ... */ }
);

// Caller must ensure spi_bus outlives panel_io
```

## API Overview

### `master_bus`

**Creation:**
- `make(host, dma_chan, config)` - Create SPI bus (result-based)
- `master_bus(host, dma_chan, config)` - Constructor (exception-based, if enabled)

**Properties:**
- `host()` - Get SPI host device
- `max_transaction_length()` - Largest transaction that the bus accepts, in bytes (with or without
  devices attached)

**Lifetime:**
- Non-copyable and move-only
- Destructor automatically cleans up resources

### `master_device`

**Creation:**
- `make(bus, config)` - Add a device to a bus (result-based)
- `master_device(bus, config)` - Constructor (exception-based, if enabled)

**Simple transfers** (each has a `try_*` result-based form and a `polling_*` busy-wait form):
- `transmit(data)` - Send a `byte_view` (any `std::byte` or `uint8_t` buffer) or a literal list
  such as `{0x9F, 0x00}`
- `receive(buf)` - Fill a writable buffer completely
- `receive<N>()` - Receive `N` bytes as a `std::array<uint8_t, N>`
- `transfer(tx, rx)` - Full-duplex transfer into a writable buffer. `tx` is a `byte_view` or a
  literal list

**Full-control transactions:**
- `transmit(transaction)` / `polling_transmit(transaction)` - Command, address, dummy and data
  phases, with lengths in bits. An unset `length` or `rx_length` is derived from the buffers (and
  the device's duplex mode)
- `queue_trans(transaction[, timeout])` - Queue asynchronously. Returns an `idfxx::future<void>`

**Bus exclusivity:**
- `lock()`, `try_lock()`, `unlock()` - Lockable, for use with `std::lock_guard`

## SPI Hosts

ESP32 provides multiple SPI hosts via `idfxx::spi::host_device`:
- `host_device::spi1` - Typically used for flash
- `host_device::spi2` - General purpose (HSPI on some chips)
- `host_device::spi3` - General purpose (VSPI on some chips)

Check your ESP32 variant's documentation for available hosts.

## DMA Channels

Via `idfxx::spi::dma_chan`:
- `dma_chan::ch_auto` - Automatic DMA channel selection (recommended)
- `dma_chan::ch_1`, `dma_chan::ch_2` - Specific DMA channels (ESP32 only)
- `dma_chan::disabled` - No DMA (limited transfer size)

## Interrupt Configuration

`bus_config::intr_levels` and `bus_config::intr_flags` control the bus interrupt. The driver rejects
the following with `errc::invalid_arg` when the bus is created:
- `intr_flag::shared`, `intr_flag::edge` and `intr_flag::disabled`
- `intr_levels` level 4, 5, 6 and `nmi`
- `intr_flag::iram`, unless `CONFIG_SPI_MASTER_ISR_IN_IRAM` is enabled. When `intr_flag::iram` is
  set, all callbacks must be in IRAM

## DMA Burst Size

With ESP-IDF 6.1 or later, `bus_config::dma_burst_size` sets the DMA burst size in bytes. If it is
not set, the driver chooses. When it is set, the value must be one of the burst sizes supported by
the chip's DMA controller. The value is ignored on chips whose burst size is not configurable.

## Important Notes

- **Dual API Pattern**: `make()` returns `idfxx::result<master_bus>`. The constructor throws
  `std::system_error` and requires `CONFIG_COMPILER_CXX_EXCEPTIONS`
- Only one bus can be initialized per SPI host
- The bus must remain alive while devices using it exist
- DMA enables larger transfers but requires DMA-capable memory
- Maximum transfer size without DMA is ~64 bytes
- With DMA, transfer size is limited by `max_transfer_sz` in config. If it is not set, the driver
  default applies
- GPIO pins must not be used by other peripherals
- Several tasks can use one device at the same time. A transaction waits to start while another task
  holds the device's `lock()` or runs a polling transaction on the device
- While a task holds the `lock()` of a device, it must not start transactions on other devices of the
  same bus. The call can wait forever, because the other device cannot use the bus

## License

Apache License 2.0 - see [LICENSE](LICENSE) for details.

# idfxx_hw_support

Hardware support: interrupt allocation, chip info, and MAC addresses.

📚 **[Full API Documentation](https://cleishm.github.io/idfxx/group__idfxx__hw__support.html)**

## Features

- Type-safe interrupt allocation flags with operator support
- Chip model identification, revision, and feature detection
- MAC address value type with reading and configuration
- EUI-64 address value type for IEEE 802.15.4 interfaces

## Requirements

- ESP-IDF 5.5 or later
- C++23 compiler

## Installation

### ESP-IDF Component Manager

Add to your project's `idf_component.yml`:

```yaml
dependencies:
  cleishm/idfxx_hw_support:
    version: "^1.3.0"
```

Or add `idfxx_hw_support` to the `REQUIRES` list in your component's `CMakeLists.txt`.

## Usage

### Interrupt Levels and Flags

```cpp
#include <idfxx/intr_alloc>

// Type-safe interrupt levels with bitwise operators
auto levels = idfxx::intr_level::level_1 | idfxx::intr_level::level_2;

// Use predefined level masks
auto low_priority = idfxx::intr_level_lowmed;  // Levels 1-3
auto high_priority = idfxx::intr_level_high;   // Levels 4-6 + NMI

// Behavioral flags (separate from levels)
auto flags = idfxx::intr_flag::shared | idfxx::intr_flag::iram;
```

### Combining Levels and Flags

```cpp
// Multiple interrupt levels
auto multi_level = idfxx::intr_level::level_1 |
                   idfxx::intr_level::level_2 |
                   idfxx::intr_level::level_3;

// Shared interrupt with a handler that can run when the cache is disabled
auto shared_iram = idfxx::intr_flag::shared | idfxx::intr_flag::iram;

// IRAM-safe interrupt handler with low/medium priority
auto levels = idfxx::intr_level_lowmed;
idfxx::flags<idfxx::intr_flag> flags{idfxx::intr_flag::iram};

// Check if specific flag is set
if (flags.contains(idfxx::intr_flag::iram)) {
    // IRAM flag is set
}
```

### Chip Info

```cpp
#include <idfxx/chip>

auto info = idfxx::chip_info::get();
auto model = info.model();           // e.g. chip_model::esp32s3
auto cores = info.cores();           // e.g. 2
auto rev = info.revision();          // e.g. 100 (v1.0)

if (info.features().contains(idfxx::chip_feature::wifi)) {
    // Chip has Wi-Fi
}
```

### MAC Addresses

```cpp
#include <idfxx/mac>

auto mac = idfxx::base_mac_address();
auto s = idfxx::to_string(mac); // "AA:BB:CC:DD:EE:FF"

// Result-based API
auto r = idfxx::try_read_mac(idfxx::mac_type::wifi_sta);
if (r) {
    auto wifi_mac = *r;
}
```

On chips with IEEE 802.15.4, that interface has an 8-byte EUI-64 address:

```cpp
auto addr = idfxx::ieee802154_address();
auto s = idfxx::to_string(addr); // "AA:BB:CC:FF:FE:DD:EE:FF"
```

## Important Notes

- **Levels vs Flags**: `intr_level` specifies which priority levels to accept, while `intr_flag`
  controls behavioral aspects like sharing and IRAM placement. APIs that need both accept them as
  separate parameters.
- **Priority Levels**: Levels 1-3 can use C/C++ handlers. Levels 4-6 and NMI require assembly
  handlers.
- **IRAM Flag**: Use `intr_flag::iram` for ISR handlers that need to run when cache is disabled
  (e.g., during flash operations).
- **Shared Interrupts**: Multiple handlers can share the same interrupt source with
  `intr_flag::shared`. On ESP-IDF 6.1 and later, `intr_flag::shared_private` restricts sharing to
  allocations that explicitly bind to the interrupt. `intr_flag::shared` and `intr_flag::edge` can't
  be combined.
- **Base MAC Address**: Set the base MAC address before any interface address is read and before any
  network interface is initialized. The address of an interface is kept once it has been derived.
- **Embedded Memory**: Only the ESP32 and ESP32-S2 report `chip_feature::embedded_flash`, and only
  the ESP32 reports `chip_feature::embedded_psram`. On other chips, a missing flag does not mean
  that the memory is absent.
- **Type Safety**: All enums are strongly typed and prevent accidental misuse.

## License

Apache License 2.0 - see [LICENSE](LICENSE) for details.

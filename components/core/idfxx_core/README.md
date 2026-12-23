# idfxx_core

Core utilities for the idfxx component family, providing foundational error handling, memory
allocators, and chrono utilities for modern C++ ESP-IDF development.

📚 **[Full API Documentation](https://cleishm.github.io/idfxx/group__idfxx__core.html)**

## Features

- **Result-based error handling** with `idfxx::result<T>` (C++23 `std::expected`)
- **ESP-IDF error code integration** via `idfxx::errc` enum
- **Chrono utilities** — FreeRTOS tick conversions, `std::chrono` clocks over the tick count and the
  RTC timer, setting the system wall-clock time, and a `picoseconds` duration alias
- **Scheduling utilities** — `delay()`, `delay_until()`, `delay(next_tick)`, `retry_for()`,
  `retry_until()`, `yield()`
- **Memory utilities** — capability flags, allocators, heap queries, walking, integrity checking
- **System information** — reset reason, restart, shutdown handlers
- **Application metadata** — version, project name, build timestamps, ELF hash
- **Random number generation** — hardware RNG with `UniformRandomBitGenerator` support
- **Byte views** — `byte_view` and `byte_span`, non-owning views that accept any `std::byte`
  or `uint8_t` buffer, so that one API accepts both kinds of buffer
- **Hex formatting and parsing** — `hex(bytes, options)` renders any byte buffer as hexadecimal
  text, with an optional separator and letter case, for `std::format` and `to_string`.
  `parse_hex()` reads hexadecimal text into the caller's buffer or into a `std::array`
- **Byte sources** — the `byte_source` concept for code that consumes a stream of bytes, with
  in-memory and `FILE*` sources
- **UTF-8 decoding** — `utf8_view` iterates UTF-8 text as code points, replacing malformed input
  with U+FFFD
- **Required config fields** — `required<T>` makes a configuration-struct field mandatory at compile
  time
- **Exception support** with `unwrap()` helper (when exceptions enabled)

## Requirements

- ESP-IDF 5.5 or later
- C++23 compiler

## Installation

### ESP-IDF Component Manager

Add to your project's `idf_component.yml`:

```yaml
dependencies:
  cleishm/idfxx_core:
    version: "^2.0.0"
```

Or add `idfxx_core` to the `REQUIRES` list in your component's `CMakeLists.txt`.

## Usage

### Error Handling

```cpp
#include <idfxx/error>

idfxx::result<int> read_sensor() {
    if (error_condition) {
        return idfxx::error(idfxx::errc::invalid_state);
    }
    return 42;
}

// Check result
auto result = read_sensor();
if (result) {
    int value = *result;
} else {
    idfxx::log::error("app", "Error: {}", result.error().value());
}
```

Codes with a standard POSIX equivalent (`invalid_arg`, `not_supported`, `timeout`, `not_allowed`)
also compare equal to the matching `std::errc` value, so portable checks such as
`result.error() == std::errc::timed_out` work across components.

### Chrono Utilities

```cpp
#include <idfxx/chrono>
#include <chrono>

using namespace std::chrono_literals;

TickType_t timeout = idfxx::chrono::ticks(100ms);
xQueueReceive(queue, &item, timeout);
```

### RTC Clock

`std::chrono::steady_clock` restarts at every boot. `rtc_clock` counts from the last power-on reset
and keeps running through deep sleep and every other kind of reset. Its time points remain
comparable across these events:

```cpp
#include <idfxx/chrono>
#include <chrono>

using namespace std::chrono_literals;
using idfxx::chrono::rtc_clock;

// Time since power-on, including time spent in deep sleep
auto uptime = rtc_clock::now().time_since_epoch();

// Rate-limit an action across deep-sleep cycles: the time point is stored in RTC memory
RTC_DATA_ATTR static rtc_clock::time_point last_report;
if (rtc_clock::now() - last_report >= 1h) {
    send_report();
    last_report = rtc_clock::now();
}
```

### System Time

`set_system_time()` sets the wall-clock time that `std::chrono::system_clock`, `time()` and
`gettimeofday()` report, for example from a battery-backed real-time clock at boot:

```cpp
#include <idfxx/chrono>
#include <chrono>

using namespace std::chrono;

idfxx::chrono::set_system_time(sys_days{2026y / November / 9} + 12h);
```

### Scheduling

```cpp
#include <idfxx/sched>
#include <chrono>

using namespace std::chrono_literals;

idfxx::delay(100ms);   // block for at least 100ms (other tasks run)
idfxx::delay(500us);   // shorter than a tick: busy-waits with microsecond precision

// Polling back-off: block until the next tick so that every other task can run
while (busy_pin.get_level() == idfxx::gpio::level::high) {
    idfxx::delay(idfxx::next_tick);
}

// Drift-free periodic loop
auto next = idfxx::chrono::tick_clock::now() + 100ms;
while (true) {
    idfxx::delay_until(next);
    next += 100ms;
    do_work();
}
```

### Memory Allocators

```cpp
#include <idfxx/memory>
#include <vector>

// ISR-safe vector using DRAM allocator
std::vector<int, idfxx::dram_allocator<int>> isr_safe_vector;

// Large buffer in external PSRAM (requires CONFIG_SPIRAM)
std::vector<uint8_t, idfxx::spiram_allocator<uint8_t>> psram_buffer;

// DMA-capable buffer for peripheral transfers
std::vector<uint8_t, idfxx::dma_allocator<uint8_t>> dma_buffer;

// 32-byte aligned DRAM buffer (e.g. for cache-line alignment)
std::vector<uint8_t, idfxx::aligned_dram_allocator<uint8_t, 32>> aligned_buffer;
```

### C-style Heap Allocation

```cpp
#include <idfxx/memory>

// Allocate from internal DRAM
void* buf = idfxx::malloc(256, idfxx::memory::capabilities::dram);
// ... use buf ...
idfxx::free(buf);

// Aligned allocation for DMA buffers
void* dma_buf = idfxx::aligned_alloc(64, 1024, idfxx::memory::capabilities::dma);
// ... use dma_buf ...
idfxx::free(dma_buf);
```

### Heap Walking and Integrity Checking

```cpp
#include <idfxx/memory>

namespace memory = idfxx::memory;

// Walk all blocks in default heap
memory::walk(memory::capabilities::default_heap, [](memory::region rgn, memory::block blk) {
    // process each block...
    return true; // continue walking
});

// Check heap integrity
bool ok = memory::check_integrity();
```

### Hex Formatting and Parsing

`idfxx::hex` presents any byte buffer accepted by `idfxx::byte_view` as hexadecimal text, two digits
per byte. Choose a separator and letter case with `hex_options`, and render it with `std::format`
or `idfxx::to_string`:

```cpp
#include <idfxx/hex>

std::array<uint8_t, 6> mac{0xAA, 0xBB, 0xCC, 0x01, 0x02, 0x03};

auto plain = idfxx::to_string(idfxx::hex(mac)); // "aabbcc010203"

idfxx::hex_options opts{.separator = ":", .letter_case = idfxx::hex_case::upper};
auto text = std::format("MAC {}", idfxx::hex(mac, opts)); // "MAC AA:BB:CC:01:02:03"
```

`idfxx::parse_hex()` reads hexadecimal text back into bytes. Each byte is two hex digits, in either
letter case. Give a separator if the text has one between bytes. The buffer form fills the front of
the caller's buffer and returns the filled prefix. The `parse_hex<N>()` form returns a
`std::array<std::byte, N>` and requires the text to encode exactly `N` bytes:

```cpp
auto addr = idfxx::parse_hex<6>("AA:BB:CC:01:02:03", ":"); // std::array<std::byte, 6>

std::array<uint8_t, 64> buf;
idfxx::byte_span key = idfxx::parse_hex("000102030405", buf); // the first 6 bytes of buf

// Result-based: check the text before using it
if (auto digest = idfxx::try_parse_hex<32>(text); digest) {
    // use *digest
}
```

### Byte Views

`idfxx::byte_view` (read-only) and `idfxx::byte_span` (writable) are non-owning views of
contiguous bytes. An API that takes one accepts whatever the caller holds: a `std::array`,
`std::vector`, `std::span` or built-in array of `std::byte` or `uint8_t`, the bytes of any object,
or a pointer and a length. Ranges of `char` are not accepted, so a string literal never silently
includes its terminating NUL:

```cpp
#include <idfxx/byte_view>

void send(idfxx::byte_view data);
size_t receive(idfxx::byte_span buf);

std::array<uint8_t, 4> header{0xDE, 0xAD, 0xBE, 0xEF};
std::vector<std::byte> payload = load_payload();
struct { uint32_t time; int16_t value; } reading{};

send(header);
send(payload);
send(std::as_bytes(std::span{&reading, 1})); // the bytes of any object

std::array<std::byte, 64> buf{};
size_t n = receive(buf);
send(idfxx::byte_view{buf}.first(n));
```

A view does not extend the lifetime of what it refers to. The buffer must outlive every use of the
view. Views are not built from braced lists of values, because the storage of the list ends with
the statement. APIs where callers commonly pass literal bytes offer an
`std::initializer_list<uint8_t>` overload instead. A `byte_span` rejects const buffers and
temporary containers.

### Byte Sources

Any type with a `result<size_t> try_read(...)` that accepts an `idfxx::byte_span` satisfies
`idfxx::byte_source`. A `std::span<uint8_t>` or `std::span<std::byte>` parameter also qualifies.
Code written against the concept accepts in-memory data, files, partitions
(`idfxx::partition_source`), network streams, and HTTP response bodies:

```cpp
#include <idfxx/byte_source>

static const uint8_t blob[] = {1, 2, 3, 4};
idfxx::memory_source mem{blob};

std::array<uint8_t, 3> buf{};
while (size_t n = mem.read(buf)) { // 3, then 1, then 0 at end of stream
    // process idfxx::byte_view{buf}.first(n)...
}

FILE* f = std::fopen("/spiffs/data.bin", "rb");
idfxx::file_source file{f}; // does not take ownership of f
while (size_t n = file.read(buf)) {
    // ...
}
std::fclose(f);
```

Generic code that accepts any byte source relies only on `try_read`, called with a
`byte_span`:

```cpp
#include <idfxx/byte_source>

idfxx::result<size_t> count_bytes(idfxx::byte_source auto& src) {
    std::array<uint8_t, 64> buf{};
    size_t total = 0;
    while (true) {
        auto n = src.try_read(idfxx::byte_span{buf});
        if (!n) {
            return idfxx::error(n.error());
        }
        if (*n == 0) {
            return total; // end of stream
        }
        total += *n;
    }
}
```

### UTF-8 Decoding

`idfxx::utf8_view` iterates UTF-8 text as `char32_t` code points. Malformed input never stops the
iteration. Each maximal ill-formed subsequence yields one U+FFFD. Each iterator reports the byte
offset of its code point:

```cpp
#include <idfxx/utf8>

idfxx::utf8_view text{"caf\xC3\xA9 \xFF!"};
for (auto it = text.begin(); it != text.end(); ++it) {
    char32_t cp = *it;       // 'c', 'a', 'f', U+00E9, ' ', U+FFFD, '!'
    size_t at = it.offset(); // 0, 1, 2, 3, 5, 6, 7
}
```

### Required Configuration Fields

`idfxx::required<T>` marks a field of a configuration struct that has no safe default. It has no
default constructor, so leaving the field out of a designated initializer fails to compile:

```cpp
#include <idfxx/required>

struct sensor_config {
    idfxx::required<std::chrono::microseconds> settle_time;
    int retries = 3;
};

sensor_config cfg{.settle_time = 2ms}; // milliseconds convert to microseconds
std::chrono::microseconds t = cfg.settle_time;
bool two_ms = cfg.settle_time == 2ms;

sensor_config bad{.retries = 5}; // compile error: settle_time is required
```

A braced list does not initialize a `required<T>` directly. Name the type instead, as in
`.pins = std::vector<idfxx::gpio>{...}`. The value is read with `get()`, `*`, `->`, or the implicit
conversion to `const T&`. `get()` and `*` return a mutable reference on a non-const `required<T>`
and an rvalue reference on an rvalue, so a move-only value such as a `std::move_only_function` can
be moved out with `std::move(cfg.callback).get()`.

## API Overview

### Error Handling (`<idfxx/error>`)

- `result<T>` - Alias for `std::expected<T, std::error_code>`
- `errc` - Enum of ESP-IDF compatible error codes
- `error(errc)` - Create `std::unexpected` from an error code enum
- `error(esp_err_t)` - Create `std::unexpected` from an ESP-IDF error code
- `error(std::error_code)` - Create `std::unexpected` from a `std::error_code` (for error
  propagation)
- `unwrap(result)` - Extract value or throw `std::system_error` (requires exceptions)

### Chrono Utilities (`<idfxx/chrono>`)

- `picoseconds` - `std::chrono::duration` with picosecond resolution
- `ticks(duration)` - Convert `std::chrono::duration` to `TickType_t`
- `tick_clock` - `std::chrono` clock over the FreeRTOS tick count, with a signed 64-bit count that
  continues past the 32-bit wrap
- `rtc_clock` - `std::chrono` clock over the RTC timer: microsecond resolution, counts from
  power-on, keeps running through deep sleep and resets
- `set_system_time(time_point)` / `try_set_system_time(time_point)` - Set the system wall-clock time
  (`std::chrono::system_clock`), truncated to microseconds

### Scheduling (`<idfxx/sched>`)

- `delay(duration)` - Delay for at least `duration`. Sub-tick durations busy-wait, and longer ones
  block
- `delay_until(time_point)` - Delay until a time point (drift-free periodic loops). A
  `tick_clock` time point wakes on its tick, without a busy-wait
- `delay(next_tick)` - Block until the next scheduler tick. Use it as the back-off in polling loops
- `retry_for(timeout, fn)` / `retry_until(deadline, fn)` - Repeat a blocking attempt until it is
  done or the timeout or deadline has passed. `fn(ticks)` makes one attempt that blocks for at most
  `ticks` ticks. It returns true when it is done, and false when the attempt timed out. As a result,
  an attempt that times out does not return before the timeout or deadline
- `yield()` - Hand the CPU to ready tasks of equal priority without blocking
- `yield_from_isr(woken)` - Request a context switch at the end of an ISR

### Memory (`<idfxx/memory>`)

- `memory::capabilities` - Composable flags enum for memory capability flags (such as `internal`,
  `spiram`, `dma` and `dram`)
- `dram_allocator<T>` - Allocates from internal DRAM (ISR-safe)
- `spiram_allocator<T>` - Allocates from external PSRAM (requires `CONFIG_SPIRAM`)
- `dma_allocator<T>` - Allocates DMA-capable memory
- `aligned_dram_allocator<T, Alignment>` - Aligned allocation from internal DRAM
- `aligned_spiram_allocator<T, Alignment>` - Aligned allocation from external PSRAM
- `aligned_dma_allocator<T, Alignment>` - Aligned DMA-capable allocation
- `malloc(size, caps)` - Allocate memory from matching heap regions
- `calloc(n, size, caps)` - Allocate zero-initialized memory from matching regions
- `realloc(ptr, size, caps)` - Reallocate memory from matching regions
- `free(ptr)` - Free memory allocated by allocation functions
- `aligned_alloc(alignment, size, caps)` - Aligned allocation from matching regions
- `aligned_calloc(alignment, n, size, caps)` - Aligned, zero-initialized allocation
- `memory::info` - Struct containing heap region statistics
- `memory::total_size(caps)` - Total size of heap regions matching capabilities
- `memory::free_size(caps)` - Current free size of matching heap regions
- `memory::largest_free_block(caps)` - Largest contiguous free block in matching regions
- `memory::minimum_free_size(caps)` - Minimum free size since boot (high-water mark)
- `memory::get_info(caps)` - Detailed heap statistics for matching regions
- `memory::walk(caps, walker)` - Walk heap blocks in matching regions
- `memory::check_integrity(caps)` / `memory::check_integrity()` - Check heap integrity
- `memory::dump(caps)` / `memory::dump()` - Dump heap structure to serial console

### System (`<idfxx/system>`)

- `reset_reason` - Enum for all chip reset reasons
- `last_reset_reason()` - Returns the reason for the most recent reset
- `restart()` - Restarts the chip
- `register_shutdown_handler()` / `try_register_shutdown_handler()` - Register shutdown callbacks
- `unregister_shutdown_handler()` / `try_unregister_shutdown_handler()` - Remove shutdown callbacks

### CPU and Task Priority (`<idfxx/cpu>`)

- `core_id` - Enum for the CPU cores of the chip (`core_0`, and `core_1` on dual-core chips)
- `task_priority` - A FreeRTOS task priority, from 0 to `configMAX_PRIORITIES - 1`. A constant
  converts implicitly (`.priority = 5`), and the compiler rejects a constant that is too large
- `task_priority::make(value)` - Makes a priority from a value that is known only when the code
  runs. Returns `invalid_arg` if the value is larger than the highest priority
- `task_priority::min()` - The lowest priority (0, the priority of the idle task)
- `task_priority::max()` - The highest priority
- `value()` - The priority level

### Application Info (`<idfxx/app>`)

- `app::version()` - Application version string
- `app::project_name()` - Project name
- `app::compile_time()` / `app::compile_date()` - Build timestamps
- `app::idf_version()` - ESP-IDF version used for the build
- `app::secure_version()` - Secure version counter
- `app::elf_sha256()` - ELF SHA-256 digest as `std::array<std::byte, 32>`
- `app::elf_sha256_hex()` - Leading hex digits of the ELF SHA-256 hash (length set by
  `CONFIG_APP_RETRIEVE_LEN_ELF_SHA`)

### Random Numbers (`<idfxx/random>`)

- `random()` - Hardware-generated random 32-bit value
- `fill_random(byte_span)` - Fill a buffer of `std::byte` or `uint8_t` with random bytes
- `random_device` - `UniformRandomBitGenerator` for use with standard distributions

### Hex Formatting and Parsing (`<idfxx/hex>`)

- `hex(bytes, options)` - Non-owning hexadecimal presentation of a `byte_view`-compatible buffer,
  two digits per byte in buffer order. The bytes and separator must outlive its use
- `hex_options` - `separator` (text between bytes, empty by default) and `letter_case`
- `hex_case` - `lower` (default) or `upper` for the digits `a`-`f`
- `to_string(hex)` - The text as a `std::string`. A `hex` also works with `std::format` (requires
  `CONFIG_IDFXX_STD_FORMAT`). There, the standard fill, alignment and width spec applies to the
  whole text, and precision and `?` are rejected
- `parse_hex(text, out, separator)` / `try_parse_hex(text, out, separator)` - Parse hexadecimal
  text into the front of `out` (`std::byte` or `uint8_t`), and return the filled prefix. Two digits
  per byte in either letter case. A non-empty separator must appear exactly once between
  consecutive bytes. Fails with `errc::invalid_arg` if the text is badly formed, and with
  `errc::invalid_size` if it encodes more bytes than `out` holds
- `parse_hex<N>(text, separator)` / `try_parse_hex<N>(text, separator)` - Parse text that encodes
  exactly `N` bytes into a `std::array<std::byte, N>`. Fails with `errc::invalid_size` if the text
  encodes a different number of bytes

### Byte Views (`<idfxx/byte_view>`)

- `byte_view` - Read-only view of contiguous bytes. Built from any contiguous range of `std::byte`
  or `uint8_t`, or a pointer and length. Converts to `std::span<const std::byte>` and
  `std::span<const uint8_t>`
- `byte_span` - Writable view. Built from lvalue ranges of non-const bytes or a pointer and
  length. Converts to `byte_view` and to spans of `std::byte` or `uint8_t`, const or not
- `data()` / `size()` / `first(n)` / `last(n)` / `subspan(offset, count)` - Span-style access and
  slicing

### Byte Sources (`<idfxx/byte_source>`)

- `byte_source` - Concept for types with a `try_read` that accepts a `byte_span` and returns
  `result<size_t>`. `try_read` returns the number of bytes read. A return of 0 for a non-empty
  buffer means the end of the stream, and callers then stop reading
- `memory_source` - Reads caller-owned bytes given as a `byte_view`. `remaining()` reports the
  bytes left
- `file_source` - Reads an open `FILE*` (not owned) from its current position
- `read(buf)` / `try_read(buf)` - Read the next bytes. Short reads are allowed before the end of
  the stream

### UTF-8 Decoding (`<idfxx/utf8>`)

- `utf8_view(text)` - Forward range of the `char32_t` code points in UTF-8 text (non-owning).
  Malformed input yields `utf8_view::replacement_character` (U+FFFD)
- `iterator::offset()` - Byte offset of the current code point in the text

### Required Fields (`<idfxx/required>`)

- `required<T>` - Holds a `T` with no default constructor. Initialized from any value implicitly
  convertible to `T` without narrowing (an integer constant that fits in an integral `T` is
  accepted)
- `get()` / `*` / `->` - Access the stored value (const, mutable, or rvalue to match the
  `required<T>`)
- Implicit conversion to `const T&`
- `==` / `!=` - Compare with another `required<T>` or with any value that `T` compares equal to

## Error Codes

The `idfxx::errc` enum provides common error codes compatible with ESP-IDF:

- `fail` - Generic failure
- `invalid_arg` - Invalid argument
- `invalid_state` - Invalid state
- `timeout` - Operation timed out
- And more...

See the [full documentation](https://cleishm.github.io/idfxx/group__idfxx__core.html) for complete
API reference.

## Important Notes

- All idfxx components depend on idfxx_core for error handling
- `result<T>` is the standard return type for fallible operations across idfxx
- Memory allocators are stateless and can be used with standard containers
- Chrono conversions handle overflow by clamping to `portMAX_DELAY`
- **`rtc_clock` accuracy depends on the RTC slow clock source**: the default internal RC oscillator
  drifts with temperature. As a result, long intervals measured across sleep also drift. Select an
  external 32 kHz crystal in the project configuration when timing across sleep needs to be
  accurate
- **`delay()` busy-waits below one tick**: durations shorter than the scheduler tick
  (`1 / CONFIG_FREERTOS_HZ`, 10 ms by default) spin the CPU for precision instead of blocking. Never
  use a short `delay()` as the back-off in a polling loop. Use `delay(next_tick)` instead, which
  always blocks until the next tick. Longer delays block and never return early, but may overshoot
  by up to one tick
- **Heap exhaustion is always fatal**: any allocation failure (C++, ESP-IDF, or FreeRTOS) throws
  `std::bad_alloc` when exceptions are enabled, or calls `abort()` otherwise. It is never returned
  as a recoverable error in `result<T>`. An `ESP_ERR_NO_MEM` that means a fixed-size resource is
  used up (a full table, no free handle) is not heap exhaustion, and is reported as an ordinary
  error. Use the ESP-IDF and FreeRTOS APIs directly if you need to handle potential out-of-memory
  conditions gracefully.
- **Heap walkers run under the heap lock**: the callback passed to `memory::walk()` runs with the
  heap's lock held, inside a critical section, so it must not allocate or free memory, block, or
  throw
- **Byte sources do not own what they read**: the buffer behind a `memory_source` must stay valid
  and unchanged, and the `FILE*` behind a `file_source` must stay open, for as long as the source is
  read from. A short read does not mean the end of the stream. Only a return of 0 for a non-empty
  buffer means the end of the stream. After a source returns that 0, stop reading. The result of
  further reads is unspecified (some sources keep returning 0, others return an error)

## License

Apache License 2.0 - see [LICENSE](LICENSE) for details.

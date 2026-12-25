# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this
repository.

## Project Overview

idfxx is a modern C++23 component library for ESP-IDF development. It provides type-safe interfaces
with dual error handling (both exception-based and result-based APIs).

## Build Commands

This is an ESP-IDF project, requring ESP-IDF 5.5+.

Common tasks are captured in the `Justfile` at the repo root (`just --list` to see all recipes). The
recipes source the ESP-IDF environment automatically when `idf.py` is not already on PATH, so they
work from a plain shell.

The sdkconfig fragments and partition tables live in `config/`, and each build dir holds its own
generated `sdkconfig` (`build/sdkconfig` for the default build), so `idf.py fullclean` discards
`menuconfig` changes; carry lasting ones into a `config/` fragment.

`just format` and `just format-check` need the clang-format major version CI uses (esp-clang from
CI's ESP-IDF, set in `CMakeLists.txt`); with any other they fail and say which they found.

### Test Groups

The project is the Unity test app, split into groups (`system`, `network`, `display`), one app each,
so that each fits the `ota_0` partition. `tests/groups.cmake` is the single source of truth: every
component with tests is in exactly one group (configuring fails otherwise), and the Justfile and CI
read the group list from it. Add a new component to a group there; when an app outgrows `ota_0`,
split or rebalance the groups rather than growing the partition.

`-D IDFXX_TEST_GROUP=<group>` selects a group's app; `-D IDFXX_TESTS="idfxx_dht;..."` (what
`just test` uses) selects components. With neither, as in a plain `idf.py reconfigure` (enough for
`format`, `format-check` and `docs`), the app holds every group's tests and need not fit `ota_0`.
The build recipes take group names (default: every group) and build each into its own dir
(`build-<group>/`, `build-noexc-<group>/`, ...):

```bash
just build [group...] [target]              # config/sdkconfig.defaults
just flash <group> [port]                   # build-<group>/, then flash and monitor
just flash-test <comp...> [target] [port]   # only those components' tests, build-test-hw/
```

### Config Matrix Builds

CI builds a matrix of configs, each building every group. The no-exceptions config is the only one
that exercises the `try_*`-only API surface. It also turns RTTI off. Each uses an isolated build dir
with its own `SDKCONFIG` (a plain `-D SDKCONFIG_DEFAULTS` on an existing build dir does not switch
configs):

```bash
just build-noexc [group...] [target]        # config/sdkconfig.defaults;config/sdkconfig.no-exceptions
just build-noipv6 [group...] [target]       # config/sdkconfig.defaults;config/sdkconfig.no-ipv6
```

### QEMU Testing

For non-hardware tests, components can be tested in QEMU. `just qemu-test` replicates the CI
qemu-test job locally: for each group, an isolated `build-qemu-<group>/` from
`config/sdkconfig.qemu` and a merged 4MB flash image, then it runs the app watching for the
`### TESTS COMPLETE ###` sentinel (log in `qemu_output_<group>.log`) and parses the summary. It
fails if any group fails or reports no summary:

```bash
# Build the QEMU flash images
just qemu-build [group...]

# Build (if needed) and run the Unity suite in QEMU (timeout per app, default 300 s)
just qemu-test [group...] [timeout]

# Build and run only some components' tests (isolated build-test/; seconds per rebuild)
just test dht gpio

# Build and run idfxx_log's and idfxx_persistent_log's tests under ESP-IDF's log v2
# (isolated build-qemu-logv2/)
just qemu-test-logv2 [timeout]

# Build and run idfxx_log's and idfxx_persistent_log's tests without the log wrapper
# (isolated build-qemu-no-all-lines/)
just qemu-test-no-all-lines [timeout]
```

Every config builds ESP-IDF's default log v1, except `qemu-test-logv2`, which adds
`config/sdkconfig.log-v2` to `config/sdkconfig.qemu`. CI runs it as the "log v2" qemu-test job.
`idfxx_log`'s sinks handle lines from the two log versions differently, so run it after changing
the sinks. Its app contains only `idfxx_log`'s and `idfxx_persistent_log`'s tests, because under
log v2 QEMU's console faults on `%.*s`, which other components use in their log calls.

`qemu-test-no-all-lines` adds `config/sdkconfig.no-all-lines` to `config/sdkconfig.qemu`, which
turns off `CONFIG_IDFXX_LOG_ALL_LINES` and `CONFIG_IDFXX_PERSISTENT_LOG_CAPTURE_ALL_LINES`, so
that nothing wraps ESP-IDF's log. CI runs it as the "no all_lines" qemu-test job. The other QEMU
runs build with both options on, so run it after changing `idfxx_log`'s sinks or
`idfxx_persistent_log`'s capture. Its app contains the same two components' tests as
`qemu-test-logv2`, and its log goes to `qemu_output_no_all_lines.log`.

A component whose tests use idfxx components outside its own dependencies lists them in
`components/<area>/<name>/tests/requires.cmake` (`set(test_requires idfxx_task)`); otherwise
`just test <name>` fails to build, and so does its group's app if no other component in the group
happens to pull them in. Each group app runs its tests
without the other groups' tests before them, so a test must set up what it needs itself (NVS, the
default event loop) rather than rely on an earlier test having done so.

CI runs a matrix of builds: with-exceptions, no-exceptions, no-ipv6, and qemu-test configurations.

### Full Matrix and Release Gate

`.github/workflows/full-matrix.yml` builds every test group for the supported chips that pull
requests do not build, each with and without exceptions. It runs weekly on `main` and on demand. It
adds no jobs to pull requests.

`upload_components.yml` publishes only a source tree that has passed both `build.yml` and
`full-matrix.yml`. Each workflow records a tree that passes as an artifact named after the tree, and
the `gate` job looks for both records. A record expires after 30 days. Before a release, start both
workflows on the commit to release if it has no records:

```bash
gh workflow run full-matrix.yml --ref main
gh workflow run build.yml --ref main
```

A dry run of `upload_components.yml` shows a warning for each missing record.

### Dependency Floors

Every idfxx dependency in a component manifest has a floor (`version: "^1.2.0"`) and an
`override_path`. The builds above follow `override_path` to the in-tree dependency, so they never
catch a floor that is too low for the APIs that a component uses.

Instead, floors are set when a component's version is bumped. Every idfxx floor in its manifest
and in its examples' manifests is set to the dependency's in-tree version. As a result, a floor is
the version that the component was built and tested against for its release.
`just update-floors [component...]` sets the floors. A component is bumped when its version
differs from its version at the latest `v*` tag. The format-check CI job runs
`scripts/check-floors.py` (`just check-floors`) and fails when a bumped component has a floor that
differs from the in-tree version. Floors on components outside idfxx are not checked.

## Architecture

### Component Structure

Components live at `components/<area>/<name>/`, one area directory for each section of the
`components/README.md` catalog. A new component goes in the area directory of its section and gets
a row in that area's `README.md`. Tooling finds a component by name with `components/*/<name>`.

Each public header `include/idfxx/<name>.hpp` has a header without an extension,
`include/idfxx/<name>`, that users include. It holds only the license line and
`#include <idfxx/<name>.hpp> // IWYU pragma: export`. The pragma tells clangd's include checker
that the short header provides the symbols of the `.hpp`. Without it, clangd reports the short
header as unused.

Supported targets: esp32, esp32s2, esp32s3, esp32c3, esp32c5, esp32c6, esp32c61, esp32h2, esp32p4.
CI builds esp32, esp32s3, esp32c6 and esp32p4 on every pull request. The full matrix workflow builds
the others (see [Full Matrix and Release Gate](#full-matrix-and-release-gate)). A component that
needs hardware that some chips do not have lists its chips under `targets` in its manifest and in
`tests/targets.cmake`.

### Core Patterns

**Dual Error Handling API**: All components provide two API styles:
- `try_*` methods return `idfxx::result<T>` (always available)
- Methods without `try_` prefix throw `std::system_error` (requires
  `CONFIG_COMPILER_CXX_EXCEPTIONS`)

**Result Type**: `idfxx::result<T>` is an alias for `std::expected<T, std::error_code>`. Use
`idfxx::error(idfxx::errc::...)` to return errors.

**Factory Pattern**: Components use `make()` static methods returning `result<T>` for result-based
construction.

**Type-safe Flags**: `idfxx::flags<E>` template provides bitfield operations on scoped enums with
type safety.

**Memory Allocators**: `dram_allocator<T>` for Data RAM allocation.

**Error Helpers**:
- `error(errc)` - Creates `std::unexpected` from an error code enum for returning from result
  functions
- `error(esp_err_t)` - Creates `std::unexpected` from an ESP-IDF error code
- `error(std::error_code)` - Creates `std::unexpected` from a `std::error_code` (for propagating
  errors between result types)
- `wrap(esp_err_t)` - Converts ESP-IDF error codes to `result<void>`
- `unwrap(result<T>)` - Extracts value or throws `std::system_error` on error. Public: lets users
  give their own result-returning code a throwing variant, or call result-only APIs from
  exception-style code (see documentation note below)

**Guarded Operations**: Internal pattern that validates object state before making ESP-IDF calls.

**Config Structs**: Classes accept a nested `struct config` with sensible defaults for
configuration:
```cpp
struct config {
    gpio reset_gpio = gpio::nc();  // optional pin
    bool mirror_x = false;
};
```

**RAII Resource Management**: Classes managing ESP-IDF resources are non-copyable and move-only,
with explicit cleanup in destructors that check for moved-from state. Parent-child relationships
(e.g., bus-device) use references in the public API; the caller ensures parents outlive children.

**Lockable Interface**: Bus classes (I2C, SPI) implement C++ Lockable (`lock()`, `try_lock()`,
`unlock()`) for use with `std::lock_guard`.

**Conditional Compilation**: Throwing methods are guarded by
`#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS`. SOC-specific features use `#if SOC_*` guards.

**Byte Buffers** (`<idfxx/byte_view>`):
- Bytes going into an API are an `idfxx::byte_view` parameter; a buffer the API fills is an
  `idfxx::byte_span`. Both accept `std::byte` and `uint8_t` ranges and `{ptr, len}`, so
  don't add pointer-length or second span-type overloads.
- Extra overloads only where they're the common case: `std::string_view` (and `std::span<char>`
  for reads) where callers pass text, `std::initializer_list<uint8_t>` where they write literal
  bytes (bus and register writes), and scalar single-byte forms. Never store an
  `initializer_list`, and don't give a view a braced-list constructor: a stored view would
  dangle.
- Read into the caller's buffer. Allocate and return a container only when the caller can't know
  the size up front; for small fixed reads add `template<size_t N> requires(N > 0)` forms returning
  `std::array`.
- What the API hands back: opaque data (payloads, file and blob contents, keys, digests) is
  `std::byte`, values read as numbers (register reads) are `uint8_t`. Views into the API's own
  storage are `byte_view`; the filled prefix of a caller's buffer is a `byte_span`.
  SHA-256 digests are `std::array<std::byte, 32>`.
- Struct fields holding caller buffers are views declared `= {}`. Generic code reads an
  `idfxx::byte_source` through a `byte_span`.

## Code Requirements

### Line Width

Code, comments and Markdown prose all wrap at 100 columns. clang-format enforces it for C++
(`ColumnLimit: 100`). In Markdown, hard-wrap paragraphs and list items at 100, indenting list
continuations to the item's content; code blocks, tables, headings and unbreakable tokens (URLs,
long inline code) may run over. Trailing comments in a struct or enum share one aligned column; when
any trailing member doc (`///<`) can't fit in that column, document every member of the scope with
leading `///` comments instead.

### API Behavior

- **Design for the typical user.** Decide what a typical user expects from the name and the docs of
  an API, and make the API do that as closely as the implementation allows. Do not document
  surprising behavior only because it is what the code easily provides. If the implementation
  cannot do what the user expects, say so in the docs.
- **A released API can change if the new behavior is right.** Judge the alternatives on their
  merits. "It is already released" is not a reason to keep a worse API or to skip a fix. Give the
  component the correct version bump, and add the change to `UPGRADING.md`.

### Naming Conventions

- **Member variables**: underscore prefix (`_handle`, `_num`)
- **Private methods**: underscore prefix (`_probe()`)
- **Enums**: `enum class` with `snake_case` values (`mode::input`, `pull_mode::pullup`)
- **Namespaces**: nested under `idfxx` (`idfxx::gpio`, `idfxx::i2c`)
- **Constants**: `constexpr` preferred over `#define`

### ESP-IDF Version Differences

Where a higher minimum ESP-IDF version would change the approach or the design, say so in a code
comment at the place where the change would be made. Name the version, and say what replaces the code
and what must stay. The comment is not needed if the preprocessor directives
(`#if ESP_IDF_VERSION ...`) already make it clear.

### Documentation

**Focus on API purpose, not implementation**: Documentation should describe what the API provides
and how to use it, not how it's implemented or what it wraps. Avoid phrases like "C++ wrapper for
ESP-IDF X" or "wraps the underlying Y API". Instead, describe functionality from the user's
perspective. Implementation details are appropriate only when exposed through the API (e.g.,
`idf_handle()` methods).

**Plain Language**: All prose is written in plain language, in the style of Simplified Technical
English: Doxygen, READMEs, Kconfig help, code comments and example comments. The reader looks for a
fact and must not need to read a sentence twice.
- Write short declarative sentences in the present tense and the active voice, with one fact per
  sentence. A semicolon between two facts becomes a period. Use a bullet list for a set of items,
  not one long sentence joined with commas and semicolons.
- Use one term for one thing, and use the same term in the header, the Kconfig help and the README.
  Text that repeats across overloads or components keeps one wording. Write "Wi-Fi" and "ePaper"
  in prose.
- Name the actor and use ordinary verbs: a sink "receives" a line, the code "passes" it, a line is
  "shortened". A level, option or setting is not an actor: write "a line that is more verbose than
  the level", not "a line that the level hides".
- Keep "that" and "which": "a line that the sink receives", not "a line the sink receives".
- Do not start a sentence with "So". State the result directly, join it to its cause, or start
  with "As a result,": "As a result, the reader can return old entries", not "So the reader can
  return old entries".
- Do not use figurative or personified wording ("costs no formatting", "the level lets it"),
  idioms, inverted sentences ("Not given are…"), invented noun phrases, or clipped asides ("and the
  like", "say", "short of").

For example, write "so that a line is only formatted if the console or a sink will use it", not "so
that a line no sink and no console wants costs no formatting".

**American English**: All wording uses American spelling: docs, comments, READMEs, examples, log
strings and identifiers (`color`, `gray`, `center`, `behavior`, `initialize`, `canceled`, `labeled`,
`toward`, `afterward`). Third-party symbols keep their own spelling (e.g. the `epaper-image`
library's `epi_colour_panel_init`, `epi_grey_panel_init`).

**Method Ordering**: Within each functional group (construction, listener registration, event
posting, etc.), methods must be ordered consistently:
1. Exception-based methods (guarded by `#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS`) appear first
2. Result-based (`try_*`) methods follow immediately after

This ordering applies to both declarations and implementations, ensuring a predictable API structure
across all components.

**Documentation Completeness**: All public methods require complete Doxygen documentation:
- **Brief description** (`@brief`) explaining the method's purpose
- **Template parameters** (`@tparam`) for all template types with clear descriptions
- **Parameters** (`@param`) for every parameter, explaining purpose and valid values
- **Return documentation** (`@return` or `@retval`) describing success values and error conditions
- **Exception documentation** (`@throws`) for exception-based methods, specifying thrown types
- **Availability notes** (`@note`) indicating when methods are conditionally compiled (e.g.,
  `CONFIG_COMPILER_CXX_EXCEPTIONS`)
- **Usage examples** (`@code`/`@endcode`) for complex or non-obvious APIs

Exception-based methods should not have abbreviated documentation. Inline implementations within
class definitions still require full documentation blocks.

**Documentation Examples**: Use the exception-based API (methods without `try_` prefix) in
documentation examples, as it's cleaner and more readable. Do not use `unwrap()` in examples where a
throwing method exists - call the throwing method instead. `unwrap()` is public (for users' own
result-based code), but it is not how idfxx APIs are meant to be called.

**Doxygen** with consistent tags:
- `@headerfile`, `@file`, `@brief` on all public items
- `@defgroup` / `@ingroup` for hierarchical organization
- `@retval` for documenting error conditions
- `@cond INTERNAL` / `@endcond` for hiding implementation details
- `[[nodiscard]]` attribute on result-returning functions, unless intentionally omitted to allow
  fire-and-forget usage. Omit `[[nodiscard]]` on cleanup/teardown operations that are unlikely to
  fail in normal use (e.g., deregister, deinit, stop) where callers reasonably don't need to check
  the result. Keep `[[nodiscard]]` on creation, initialization, and operations where failure
  indicates a real problem the caller should handle.

**Discarded Results**: Do not cast a call to `void` to discard its result. If the function is not
`[[nodiscard]]`, call it without a cast. If it is, handle the result. Where the result really does
not matter (e.g. cleanup in a destructor, or a test that expects a throw), assign it to
`std::ignore` (`<tuple>`). If callers of an idfxx function often discard its result, check whether
its `[[nodiscard]]` is right. In a test, assert that a setup call succeeds. C sources have no
`std::ignore`, so the rule does not apply to them.

**Component README** structure:
1. Title and one-line description
2. Link to Doxygen API docs
3. Features (bulleted list)
4. Requirements (ESP-IDF version, C++23, dependencies)
5. Installation (ESP-IDF Component Manager)
6. Usage (exception-based example, then result-based example)
7. API Overview (key methods summary)
8. Error Handling (component-specific error codes)
9. Important Notes (gotchas and tips)
10. License

**Example README**: Every example under `components/<area>/<name>/examples/` needs a `README.md`
(the ESP Component Registry displays it). Follow
`components/peripherals/idfxx_gpio/examples/blink/README.md`:
1. Title and one-line summary
2. What it demonstrates (APIs used, in order; which API style)
3. Hardware required (parts, wiring/pins, where to change them)
4. Configuration (only if the user must set something first)
5. How to use (`idf.py create-project-from-example "cleishm/<component>:<example>"`, then set-target
   and flash)

No supported-targets table or example output (both go stale); note target restrictions in Hardware
required.

### Testing

- Compile-time validation with `static_assert` for type properties and enum values
- Runtime tests use ESP-IDF Unity framework: `TEST_CASE("name", "[tag]")`
- Tests verify enum values match ESP-IDF constants
- Every behavior change has a test for the new behavior, also for an edge case. A change without the
  test is not finished
- **Do not use GPIO 19 or GPIO 20 in tests** — these are the USB D-/D+ pins on ESP32-S3 and
  configuring them for peripheral output (e.g., LEDC) hangs when USB-JTAG/Serial is active
- **Do not use GPIO 26–32 in tests on ESP32-S3 modules with embedded flash/PSRAM** — these pins are
  connected to the SPI flash/PSRAM. Driving them from a peripheral hijacks the flash CS/CLK/data
  lines; the next IROM fetch then reads 0xFF from the disabled flash, poisoning ICache and causing
  IllegalInstruction crashes that look like cache-coherency bugs (see espressif/esp-idf#18518). GPIO
  26 is the most commonly mistaken pin (it's the flash CS line)

### Commits and Pull Requests

- **Each commit is a finished change.** If a later change on the same branch fixes or replaces code
  that an earlier commit on the branch added, fold it into that commit and force-push the branch. Do
  not add a fix-up commit. Never rewrite `main`.
- **Commit messages and PR descriptions state only what the change does.** Do not mention things
  that stay the same, the work that led to the change, other branches, or the tests that were run.

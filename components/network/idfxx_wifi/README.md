# idfxx_wifi

Type-safe Wi-Fi management for ESP32.

📚 **[Full API Documentation](https://cleishm.github.io/idfxx/group__idfxx__wifi.html)**

## Features

- Wi-Fi lifecycle management via namespace-level free functions
- Station (STA) mode with connection management and power save
- Access point (AP) mode with station tracking and deauthentication
- AP scanning with blocking and non-blocking modes
- Type-safe enumerations for roles, authentication, bandwidth, power save, and protocols
- Event integration for connection, disconnection, IP assignment, scan completion, and more
- Domain-specific error codes with `std::error_code` integration
- Advanced features: promiscuous mode, CSI, FTM, raw 802.11 TX, vendor IE, country/regulatory

## Requirements

- ESP-IDF 5.5 or later
- C++23 compiler
- System event loop must be created before use
- NVS flash must be initialized before `init()` while Wi-Fi NVS is enabled (the default), for
  example with `idfxx::nvs::flash::init()` from `idfxx_nvs`

## Installation

### ESP-IDF Component Manager

Add to your project's `idf_component.yml`:

```yaml
dependencies:
  cleishm/idfxx_wifi:
    version: "^5.0.0"
```

Or add `idfxx_wifi` to the `REQUIRES` list in your component's `CMakeLists.txt`.

## Usage

### Quick Station Connect

`connect_sta` performs the common station start-up sequence. It sets the station as the only role,
applies the configuration, starts Wi-Fi, connects, and blocks until an IPv4 address is acquired (or
the timeout elapses). Each time the station is disconnected before it acquires an address, it
connects again:

```cpp
#include <idfxx/wifi>
#include <idfxx/netif>
#include <idfxx/nvs>
#include <idfxx/event>

using namespace std::chrono_literals;

idfxx::nvs::flash::init();
idfxx::event_loop::create_system();
idfxx::netif::init();
auto sta_netif = idfxx::wifi::make_sta_netif();
idfxx::wifi::init();

auto ip = idfxx::wifi::connect_sta({
    .ssid = "MyNetwork",
    .password = "secret123",
}, 30s);
```

### Basic Station Example

For full control over the sequence, use the step-by-step API. If `CONFIG_COMPILER_CXX_EXCEPTIONS` is
enabled:

```cpp
#include <idfxx/wifi>
#include <idfxx/netif>
#include <idfxx/nvs>
#include <idfxx/event>
#include <idfxx/log>

// Initialize prerequisites (call once at startup)
idfxx::nvs::flash::init();
idfxx::event_loop::create_system();
idfxx::netif::init();
auto sta_netif = idfxx::wifi::make_sta_netif();

// Register event handlers
auto& loop = idfxx::event_loop::system();
loop.listener_add(idfxx::wifi::sta_connected,
    [](const idfxx::wifi::connected_event_data& info) {
        idfxx::log::info("wifi", "Connected to {}", info.ssid);
    });
loop.listener_add(idfxx::netif::sta_got_ip4,
    [](const idfxx::netif::ip4_event_data& info) {
        idfxx::log::info("wifi", "Got IP address");
    });

try {
    // Initialize with default Kconfig settings
    idfxx::wifi::init();

    // Or customize initialization parameters
    // idfxx::wifi::init({.static_rx_buf_num = 8, .nvs_storage = false});

    idfxx::wifi::set_roles(idfxx::wifi::role::sta);
    idfxx::wifi::set_sta_config({
        .ssid = "MyNetwork",
        .password = "secret123",
        .auth_threshold = idfxx::wifi::auth_mode::wpa2_psk,
    });
    idfxx::wifi::start();
    idfxx::wifi::connect();

    // ... application code ...

} catch (const std::system_error& e) {
    idfxx::log::error("wifi", "Wi-Fi error: {}", e.what());
}
```

### Basic Access Point Example

```cpp
#include <idfxx/wifi>
#include <idfxx/netif>
#include <idfxx/nvs>
#include <idfxx/event>
#include <idfxx/log>

// Initialize prerequisites (call once at startup)
idfxx::nvs::flash::init();
idfxx::event_loop::create_system();
idfxx::netif::init();
auto ap_netif = idfxx::wifi::make_ap_netif();

// Register AP event handlers
auto& loop = idfxx::event_loop::system();
loop.listener_add(idfxx::wifi::ap_sta_connected,
    [](const idfxx::wifi::ap_sta_connected_event_data& info) {
        idfxx::log::info("wifi", "Station connected (AID: {})", info.aid);
    });
loop.listener_add(idfxx::wifi::ap_sta_disconnected,
    [](const idfxx::wifi::ap_sta_disconnected_event_data& info) {
        idfxx::log::info("wifi", "Station disconnected (AID: {})", info.aid);
    });

try {
    idfxx::wifi::init();
    idfxx::wifi::set_roles(idfxx::wifi::role::ap);
    idfxx::wifi::set_ap_config({
        .ssid = "MyAccessPoint",
        .password = "ap_password",
        .channel = 6,
        .authmode = idfxx::wifi::auth_mode::wpa2_psk,
        .max_connection = 4,
    });
    idfxx::wifi::start();

    // Query connected stations
    auto stations = idfxx::wifi::get_sta_list();
    for (const auto& sta : stations) {
        idfxx::log::info("wifi", "Station RSSI: {}", sta.rssi);
    }

} catch (const std::system_error& e) {
    idfxx::log::error("wifi", "Wi-Fi error: {}", e.what());
}
```

### Result-based API

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is *not* enabled, the result-based API must be used:

```cpp
#include <idfxx/wifi>
#include <idfxx/netif>
#include <idfxx/nvs>
#include <idfxx/log>

// Initialize prerequisites
idfxx::nvs::flash::try_init();
idfxx::event_loop::try_create_system();
idfxx::netif::try_init();
auto netif = idfxx::wifi::try_make_sta_netif();

// Initialize and configure
if (auto r = idfxx::wifi::try_init(); !r) {
    idfxx::log::error("wifi", "Failed to init: {}", r.error().message());
    return;
}
if (auto r = idfxx::wifi::try_set_roles(idfxx::wifi::role::sta); !r) {
    idfxx::log::error("wifi", "Failed to set roles: {}", r.error().message());
    return;
}
if (auto r = idfxx::wifi::try_set_sta_config({
        .ssid = "MyNetwork",
        .password = "secret123",
    }); !r) {
    idfxx::log::error("wifi", "Failed to configure: {}", r.error().message());
    return;
}

// Start and connect
if (auto r = idfxx::wifi::try_start(); !r) {
    idfxx::log::error("wifi", "Failed to start: {}", r.error().message());
    return;
}
if (auto r = idfxx::wifi::try_connect(); !r) {
    idfxx::log::error("wifi", "Failed to connect: {}", r.error().message());
    return;
}
```

### Scanning for Access Points

```cpp
idfxx::wifi::init();
idfxx::wifi::set_roles(idfxx::wifi::role::sta);
idfxx::wifi::set_sta_config({.ssid = "MyNetwork", .password = "secret123"});
idfxx::wifi::start();

// Blocking scan (waits for results)
auto aps = idfxx::wifi::scan();
for (const auto& ap : aps) {
    idfxx::log::info("wifi", "Found: {} (RSSI: {})", ap.ssid, ap.rssi);
}

// Non-blocking scan (use with event loop)
idfxx::wifi::scan_start({.channel = 6, .show_hidden = true});
// Listen for wifi::event_id::scan_done, then call:
// auto results = idfxx::wifi::scan_get_results();
```

## API Overview

The component provides two API styles:
- **Exception-based API** (requires `CONFIG_COMPILER_CXX_EXCEPTIONS`) — functions throw
  `std::system_error` on error
- **Result-based API** (always available) — functions prefixed with `try_*` return `result<T>`

All functions listed below have a corresponding `try_*` variant that returns `result<T>`.

### Lifecycle

`init(init_config)`, `deinit()`, `start()`, `stop()`, `restore()`

`init_config` also exposes `privacy_enhancements` and `rmac_auto_reset_interval` (1-24 hours) for
station privacy. These are available on ESP-IDF 6.1 and later only.

### Roles & Configuration

`set_roles(flags<role>)` / `get_roles()`, `set_sta_config(sta_config)` / `get_sta_config()`,
`set_ap_config(ap_config)` / `get_ap_config()`

### Connection

`connect()`, `connect(timeout)` (waits for and returns the acquired IPv4 info),
`connect_sta(sta_config, timeout)` (the station-only start-up sequence in one call, returns the
acquired IPv4 info), `disconnect()`, `deauth_sta(aid)`, `get_sta_list()`, `ap_get_sta_aid(mac)`,
`sta_get_aid()`, `get_negotiated_phymode()`, `get_ap_info()`

### Scanning

`scan(scan_config)` (blocking), `scan_start(scan_config)` / `scan_get_results()` (non-blocking),
`scan_stop()`, `scan_get_ap_num()`, `clear_ap_list()`, `set_scan_parameters(scan_default_params)` /
`get_scan_parameters()`

### Network Configuration

`set_power_save(power_save)` / `get_power_save()`, `set_bandwidth(role, bandwidth)` /
`get_bandwidth(role)`, `set_mac(role, mac)` / `get_mac(role)`, `set_channel(primary, second)` /
`get_channel()`, `set_max_tx_power(quanta::electro::centi_dbm)` / `get_max_tx_power()`,
`set_rssi_threshold(quanta::electro::dbm)` / `get_rssi()`, `set_country(country_config)` /
`get_country()`, `set_country_code(string_view, ieee80211d_enabled)` / `get_country_code()`,
`set_protocol(role, flags<protocol>)` / `get_protocol(role)`, `set_band(band)` / `get_band()`,
`set_storage(storage)`

### Advanced Features

- **Promiscuous mode**: `set_promiscuous(bool)`, `set_promiscuous_rx_cb(callback)`,
  `set_promiscuous_filter(flags)` / `set_promiscuous_ctrl_filter(flags)`
- **CSI**: `set_csi(bool)`, `set_csi_config(csi_config)`, `set_csi_rx_cb(callback, ctx)` (fields of
  `csi_config` vary by target: Wi-Fi 4/5 vs Wi-Fi 6 HE)
- **FTM**: `ftm_initiate_session(config)`, `ftm_end_session()`,
  `ftm_resp_set_offset(quanta::spatial::centimeters)`, `ftm_get_report(max_entries)`
- **Raw 802.11**: `tx_80211(role, byte_view, en_sys_seq)`, `register_80211_tx_cb(callback)`
- **Vendor IE**: `set_vendor_ie(enable, type, id, byte_view)` (the whole element, copied),
  `set_vendor_ie_cb(callback, ctx)` (the callback receives each element as a `byte_view`)

See the [full API documentation](https://cleishm.github.io/idfxx/group__idfxx__wifi.html) for
complete details.

## Error Handling

The `idfxx::wifi::errc` enum provides Wi-Fi-specific error codes:

- `not_init` - Wi-Fi driver not initialized
- `not_started` - Wi-Fi driver not started
- `not_stopped` - Wi-Fi driver not stopped
- `if_error` - Wi-Fi interface error
- `mode` - Wi-Fi mode error
- `state` - Wi-Fi internal state error
- `conn` - Wi-Fi internal control block of station error
- `nvs` - Wi-Fi internal NVS module error
- `mac` - MAC address is invalid
- `ssid` - Invalid SSID
- `password` - Invalid password
- `timeout` - Operation timed out
- `wake_fail` - Wi-Fi is in sleep state and wakeup failed
- `would_block` - The caller would block
- `not_connect` - Station not connected
- `post` - Failed to post event to Wi-Fi task
- `init_state` - Invalid Wi-Fi state when init/deinit is called
- `stop_state` - Wi-Fi stop in progress
- `not_assoc` - Wi-Fi connection not associated
- `tx_disallow` - Wi-Fi TX is disallowed
- `twt_full` - No available TWT flow ID
- `twt_setup_timeout` - TWT setup response timeout
- `twt_setup_txfail` - TWT setup frame TX failed
- `twt_setup_reject` - TWT setup request was rejected by AP
- `discard` - Frame discarded
- `roc_in_progress` - Remain-on-channel operation in progress

## Events

Wi-Fi and IP events are available via the idfxx event loop using type-safe typed events:

- `wifi::events` — Wi-Fi event base (station start/stop, connect/disconnect, scan, AP events, FTM,
  TWT, NAN)
- `netif::ip_events` — IP event base (got IP, lost IP, AP station IP assigned, got IPv6), defined
  in `idfxx_netif`

Typed event constants (e.g., `wifi::sta_connected`, `netif::sta_got_ip4`) pair an event ID with its
data type. With them, listener registration is type-safe, and callbacks receive the correct data
type directly:

```cpp
// Wi-Fi events with data - callback receives const reference
loop.listener_add(wifi::sta_connected,
    [](const wifi::connected_event_data& info) { ... });

// Wi-Fi events without data - callback takes no arguments
loop.listener_add(wifi::sta_start, []() { ... });

// IP events (from idfxx_netif)
loop.listener_add(netif::sta_got_ip4,
    [](const netif::ip4_event_data& info) { ... });
```

## Important Notes

- **Dual API Pattern**: `try_*` functions return `idfxx::result<T>`. Throwing functions raise
  `std::system_error` and require `CONFIG_COMPILER_CXX_EXCEPTIONS`.
- **Procedural API**: Wi-Fi is managed through namespace-level free functions rather than class
  instances, because the Wi-Fi subsystem is global.
- **Prerequisites**: Create the system event loop before using Wi-Fi functions. Most applications
  will also need to initialize `idfxx::netif::init()` and create the appropriate default netif
  (`idfxx::wifi::make_sta_netif()` for STA, `idfxx::wifi::make_ap_netif()` for AP).
- **NVS**: With Wi-Fi NVS enabled (the default), the driver stores its settings in NVS, and
  `init()` fails if NVS flash is not initialized. Initialize it first with
  `idfxx::nvs::flash::init()`. If that fails with `nvs::errc::no_free_pages` or
  `nvs::errc::new_version_found`, erase NVS with `idfxx::nvs::flash::erase()` and initialize it
  again, as the examples do.
- **Listener stack**: Listeners on the system event loop run on the system event task. Its stack
  is `CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE` (2304 bytes by default), which is too small for
  listeners that format log messages. The examples set it to 4096.
- **No auto-reconnect**: `connect(timeout)` and `connect_sta` connect again only until the station
  acquires an address. Implement reconnection after a later disconnect in a `sta_disconnected`
  listener.
- **Persisted configuration**: With Wi-Fi NVS enabled (the default), the driver stores the roles and
  configurations that you set in flash and restores them at the next `init()`, even after a reboot.
  Set the roles and configuration that you need each session rather than relying on `get_roles()`
  or the `get_*_config()` values after `init()`.
- **`connect_sta` is station-only**: It sets the station as the only role, which stops a running
  access point. To run both, call `set_roles(role::sta | role::ap)`, configure both, `start()`, and
  then `connect(timeout)`.
- **TX power units**: `set_max_tx_power` / `get_max_tx_power` use typed `quanta::electro` levels
  (range 2–20 dBm). Whole-dBm values such as `20_dBm` convert implicitly. The hardware applies
  power in 0.25 dBm steps, and `quanta::electro::centi_dbm` holds the exact value. The hardware may
  also clamp the power to a lower supported level. Because of the steps and the clamping, the value
  read back can differ from the value set.
- **Callback context**: Promiscuous mode, CSI, and FTM callbacks run in the Wi-Fi task context. Keep
  processing minimal or defer work to another task.
- **Exceptions in callbacks**: With exceptions enabled, an exception thrown by a promiscuous-mode,
  vendor IE, or CSI callback is logged and otherwise ignored. Wi-Fi continues to deliver later
  packets and records.
- **FTM support**: Requires both initiator and responder to support FTM. Check
  `ap_record::ftm_responder` and `ap_record::ftm_initiator` fields from scan results.

## License

Apache License 2.0 - see [LICENSE](LICENSE) for details.

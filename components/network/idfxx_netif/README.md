# idfxx_netif

Type-safe network interface management for ESP32.

📚 **[Full API Documentation](https://cleishm.github.io/idfxx/group__idfxx__netif.html)**

## Features

- RAII network interface lifecycle management with move-only ownership
- IPv4 and IPv6 address value types with string conversion and formatting
- DHCP client and server control, with DHCP server options (lease time and range, router and DNS
  offers, captive-portal URI)
- DNS server configuration
- SNTP time synchronization client
- IP event integration (got IP, lost IP, AP station IP assigned, IPv6)
- Network interface flags, hostname, MAC address, and route priority
- NAPT (Network Address Port Translation) support
- Domain-specific error codes with `std::error_code` integration

## Requirements

- ESP-IDF 5.5 or later
- C++23 compiler
- System event loop must be created before use

## Installation

### ESP-IDF Component Manager

Add to your project's `idf_component.yml`:

```yaml
dependencies:
  cleishm/idfxx_netif:
    version: "^2.1.0"
```

Or add `idfxx_netif` to the `REQUIRES` list in your component's `CMakeLists.txt`.

## Usage

### Basic Network Interface Setup

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is enabled:

```cpp
#include <idfxx/netif>
#include <idfxx/event>
#include <idfxx/log>
#include <idfxx/wifi>

// Initialize prerequisites (call once at startup)
idfxx::event_loop::create_system();
idfxx::netif::init();
auto sta_netif = idfxx::wifi::make_sta_netif();

// Register IP event handlers
auto& loop = idfxx::event_loop::system();
loop.listener_add(idfxx::netif::sta_got_ip4,
    [](const idfxx::netif::ip4_event_data& info) {
        idfxx::log::info("netif", "Got IP: {}", info.ip4.ip);
    });

// Query interface properties
auto hostname = sta_netif.get_hostname();
auto ip = sta_netif.get_ipv4_info();
```

### Result-based API

If `CONFIG_COMPILER_CXX_EXCEPTIONS` is *not* enabled:

```cpp
#include <idfxx/netif>

// Initialize
if (auto r = idfxx::netif::try_init(); !r) {
    // handle error
    return;
}

// Query the hostname
if (auto r = sta_netif.try_get_hostname(); r) {
    auto hostname = *r;
}
```

### DHCP Server Options

A Wi-Fi access point's DHCP server starts automatically. Options can only be changed while the
server is stopped, so stop the server before you start it with a configuration:

```cpp
#include <idfxx/netif>
#include <idfxx/wifi>

auto ap_netif = idfxx::wifi::make_ap_netif();

ap_netif.dhcp_server_stop();
ap_netif.dhcp_server_start({
    .lease_time = std::chrono::hours(2),
    .captive_portal_uri = "http://192.168.4.1/",
});
```

Options left unset keep their current setting. A captive-portal URI can be replaced but not
withdrawn. Once a URI is offered, the interface keeps offering it until the interface is destroyed.

### SNTP Time Synchronization

```cpp
#include <idfxx/netif>

idfxx::netif::sntp::init({
    .servers = {"pool.ntp.org", "time.google.com"},
});

// Wait for time sync (blocking)
if (idfxx::netif::sntp::sync_wait(std::chrono::seconds(10))) {
    // Time is synchronized
}

// Cleanup
idfxx::netif::sntp::deinit();
```

## API Overview

The component provides two API styles:
- **Exception-based API** (requires `CONFIG_COMPILER_CXX_EXCEPTIONS`) — methods throw
  `std::system_error` on error
- **Result-based API** (always available) — methods prefixed with `try_*` return `result<T>`

### IP Address Types (from `idfxx::net` in `idfxx_core`)

- `net::ipv4_addr` — IPv4 address value type with construction from octets and string conversion
- `net::ipv6_addr` — IPv6 address value type with zone ID support
- `net::ipv4_info` — IPv4 address, netmask, and gateway aggregate
- `net::ipv6_info` — IPv6 address aggregate
- `dns_info` — DNS server address (uses `net::ipv4_addr`)

### Subsystem Lifecycle

`init()`, `deinit()`

### Network Interface (interface class)

**Status**: `is_up()`, `key()`, `description()`, `get_route_priority()` / `set_route_priority()`,
`get_flags()`, `got_ip4_event()`, `lost_ip4_event()`

**IDF Interop**: `take()`, `wrap()`, `idf_handle()`

**MAC**: `get_mac()` / `set_mac()`

**Hostname**: `get_hostname()` / `set_hostname()`

**IPv4**: `get_ipv4_info()` / `set_ipv4_info()`

**IPv6**: `create_ipv6_linklocal()`, `get_ipv6_linklocal()`, `get_ipv6_global()`, `get_all_ipv6()`,
`get_all_preferred_ipv6()`

**Static IPv6 neighbors** (ESP-IDF 6.1+, `CONFIG_LWIP_ND6_SUPPORT_STATIC_ENTRIES`):
`add_static_neighbor()`, `remove_static_neighbor()`

**DHCP Client**: `dhcp_client_start()`, `dhcp_client_stop()`, `is_dhcp_client_running()`

**DHCP Server** (`CONFIG_LWIP_DHCPS`): `dhcp_server_start()`, `dhcp_server_start(config)` (applies
a `dhcp_server_config` first), `dhcp_server_stop()`, `is_dhcp_server_running()`

**DNS**: `set_dns()` / `get_dns()`

**NAPT**: `napt_enable()`

### Discovery

`get_nr_of_ifs()`, `get_default()`, `set_default()`, `find_by_key()`

### SNTP

`sntp::init()`, `sntp::start()`, `sntp::deinit()`, `sntp::sync_wait()`

## Error Handling

The `idfxx::netif::errc` enum provides netif-specific error codes:

- `invalid_params` — Invalid parameters
- `if_not_ready` — Interface not ready
- `dhcpc_start_failed` — DHCP client start failed
- `dhcp_already_started` — DHCP already started
- `dhcp_already_stopped` — DHCP already stopped
- `no_mem` — Out of memory
- `dhcp_not_stopped` — DHCP not stopped
- `driver_attach_failed` — Driver attach failed
- `init_failed` — Initialization failed
- `dns_not_configured` — DNS not configured
- `mld6_failed` — MLD6 operation failed
- `ipv6_addr_failed` — IPv6 address operation failed
- `dhcps_start_failed` — DHCP server start failed
- `tx_failed` — Transmit failed

## Events

IP events are available via the idfxx event loop using type-safe typed events:

- `netif::ip_events` — IP event base

Typed event constants pair an event ID with its data type:

```cpp
// Events with data — callback receives const reference
loop.listener_add(netif::sta_got_ip4,
    [](const netif::ip4_event_data& info) { ... });

// Events without data — callback takes no arguments
loop.listener_add(netif::sta_lost_ip4, []() { ... });
```

Available events: `sta_got_ip4`, `sta_lost_ip4`, `ap_sta_ip4_assigned`, `got_ip6`, `eth_got_ip4`,
`eth_lost_ip4`, `ppp_got_ip4`, `ppp_lost_ip4`.

## Important Notes

- **Dual API Pattern**: `try_*` methods return `idfxx::result<T>`. Throwing methods raise
  `std::system_error` and require `CONFIG_COMPILER_CXX_EXCEPTIONS`.
- **RAII Ownership**: An `interface` is owning or non-owning. An owning interface, such as one
  from `idfxx::wifi::make_sta_netif()`, stops any running DHCP client or server and destroys its
  network interface handle on destruction. A non-owning interface, such as one from
  `get_default()` or `find_by_key()`, does not manage the handle's lifetime. The underlying
  interface must outlive it. Only an owning interface can set a DHCP server captive-portal URI.
  `interface` is non-copyable and move-only.
- **Close sockets before you destroy an owning interface.** Also close connections, and stop the
  services that use the interface, such as mDNS and HTTP servers. A socket can hold unread packets
  that were received on the interface. If a packet is freed after the interface is destroyed, for
  example when the socket is closed, the device can crash. C++ destroys local objects in the reverse
  order of their declaration, so declare the interface before the sockets that use it.
- **Prerequisites**: Create the system event loop before using netif functions. Call `init()` before
  creating any network interfaces.
- **IP Address Byte Order**: `ipv4_addr` stores addresses in network byte order.
- **DHCP Server Options**: `dhcp_server_start(config)` fails with `dhcp_already_started` while the
  server runs. The lease time is rounded up to whole `CONFIG_LWIP_DHCPS_LEASE_UNIT` seconds.
  The DHCP server API is absent when `CONFIG_LWIP_DHCPS` is disabled.

## License

Apache License 2.0 - see [LICENSE](LICENSE) for details.

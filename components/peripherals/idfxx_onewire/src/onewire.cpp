// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/onewire>

#include <esp_log.h>
#include <onewire.h>

namespace {
const char* TAG = "idfxx::onewire";

std::vector<idfxx::onewire::address>
search_devices(onewire_search_t& search, gpio_num_t pin, size_t max_devices) {
    std::vector<idfxx::onewire::address> devices;
    devices.reserve(max_devices);
    for (size_t i = 0; i < max_devices; ++i) {
        onewire_addr_t addr = onewire_search_next(&search, pin);
        if (addr == ONEWIRE_NONE) {
            break;
        }
        devices.emplace_back(addr);
    }
    return devices;
}
} // namespace

// Verify ONEWIRE_NONE matches address::none()
static_assert(idfxx::onewire::address::none().raw() == ONEWIRE_NONE);

namespace idfxx::onewire {

// -- CRC utilities -----------------------------------------------------------

// Computed here rather than by onewire_crc8/onewire_crc16, which limit the input length (a
// uint8_t length and a uint16_t loop counter respectively). Results are identical.

uint8_t crc8(byte_view data) {
    uint8_t crc = 0;
    for (uint8_t byte : std::span<const uint8_t>{data}) {
        crc ^= byte;
        for (int i = 0; i < 8; ++i) {
            crc = static_cast<uint8_t>((crc & 0x01) ? (crc >> 1) ^ 0x8C : crc >> 1);
        }
    }
    return crc;
}

uint16_t crc16(byte_view data, uint16_t crc_iv) {
    uint16_t crc = crc_iv;
    for (uint8_t byte : std::span<const uint8_t>{data}) {
        crc ^= byte;
        for (int i = 0; i < 8; ++i) {
            crc = static_cast<uint16_t>((crc & 0x0001) ? (crc >> 1) ^ 0xA001 : crc >> 1);
        }
    }
    return crc;
}

bool check_crc16(byte_view data, byte_view inverted_crc, uint16_t crc_iv) {
    if (inverted_crc.size() != 2) {
        return false;
    }
    auto crc = static_cast<uint16_t>(~crc16(data, crc_iv));
    return (crc & 0xFF) == std::to_integer<uint8_t>(inverted_crc[0]) &&
        (crc >> 8) == std::to_integer<uint8_t>(inverted_crc[1]);
}

// -- bus ---------------------------------------------------------------------

result<bus> bus::make(gpio pin) {
    if (!pin.is_connected()) {
        ESP_LOGD(TAG, "Cannot create bus: GPIO pin is not connected");
        return error(errc::invalid_state);
    }
    return bus(pin, validated{});
}

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
bus::bus(gpio pin)
    : bus(unwrap(make(pin))) {}
#endif

bool bus::reset() {
    if (!_mux) {
        return false;
    }
    std::scoped_lock lock(*_mux);
    return onewire_reset(_pin.idf_num());
}

result<void> bus::try_select(address addr) {
    if (!_mux) {
        return error(errc::invalid_state);
    }
    std::scoped_lock lock(*_mux);
    if (!onewire_select(_pin.idf_num(), addr.raw())) {
        ESP_LOGD(TAG, "Failed to select device");
        return error(errc::fail);
    }
    return {};
}

result<void> bus::try_skip_rom() {
    if (!_mux) {
        return error(errc::invalid_state);
    }
    std::scoped_lock lock(*_mux);
    if (!onewire_skip_rom(_pin.idf_num())) {
        ESP_LOGD(TAG, "Failed to skip ROM");
        return error(errc::fail);
    }
    return {};
}

result<void> bus::try_write(uint8_t value) {
    if (!_mux) {
        return error(errc::invalid_state);
    }
    std::scoped_lock lock(*_mux);
    if (!onewire_write(_pin.idf_num(), value)) {
        ESP_LOGD(TAG, "Failed to write byte");
        return error(errc::fail);
    }
    return {};
}

result<void> bus::try_write(byte_view data) {
    if (!_mux) {
        return error(errc::invalid_state);
    }
    std::scoped_lock lock(*_mux);
    std::span<const uint8_t> bytes = data;
    if (!onewire_write_bytes(_pin.idf_num(), bytes.data(), bytes.size())) {
        ESP_LOGD(TAG, "Failed to write %zu bytes", data.size());
        return error(errc::fail);
    }
    return {};
}

result<uint8_t> bus::try_read() {
    if (!_mux) {
        return error(errc::invalid_state);
    }
    std::scoped_lock lock(*_mux);
    int value = onewire_read(_pin.idf_num());
    if (value < 0) {
        ESP_LOGD(TAG, "Failed to read byte");
        return error(errc::fail);
    }
    return static_cast<uint8_t>(value);
}

result<void> bus::try_read(byte_span buf) {
    if (!_mux) {
        return error(errc::invalid_state);
    }
    std::scoped_lock lock(*_mux);
    std::span<uint8_t> bytes = buf;
    if (!onewire_read_bytes(_pin.idf_num(), bytes.data(), bytes.size())) {
        ESP_LOGD(TAG, "Failed to read %zu bytes", buf.size());
        return error(errc::fail);
    }
    return {};
}

result<void> bus::try_power() {
    if (!_mux) {
        return error(errc::invalid_state);
    }
    std::scoped_lock lock(*_mux);
    if (!onewire_power(_pin.idf_num())) {
        ESP_LOGD(TAG, "Failed to power bus");
        return error(errc::fail);
    }
    return {};
}

void bus::depower() noexcept {
    if (!_mux) {
        return;
    }
    std::scoped_lock lock(*_mux);
    onewire_depower(_pin.idf_num());
}

result<std::vector<address>> bus::try_search(size_t max_devices) {
    if (!_mux) {
        return error(errc::invalid_state);
    }
    std::scoped_lock lock(*_mux);
    onewire_search_t search;
    onewire_search_start(&search);
    auto devices = search_devices(search, _pin.idf_num(), max_devices);
    ESP_LOGD(TAG, "Found %zu device(s) on GPIO%d", devices.size(), _pin.num());
    return devices;
}

result<std::vector<address>> bus::try_search_family(uint8_t family_code, size_t max_devices) {
    if (!_mux) {
        return error(errc::invalid_state);
    }
    std::scoped_lock lock(*_mux);
    onewire_search_t search;
    onewire_search_prefix(&search, family_code);
    auto devices = search_devices(search, _pin.idf_num(), max_devices);
    ESP_LOGD(TAG, "Found %zu device(s) on GPIO%d", devices.size(), _pin.num());
    return devices;
}

} // namespace idfxx::onewire

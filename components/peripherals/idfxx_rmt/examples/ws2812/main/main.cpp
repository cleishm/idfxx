// SPDX-License-Identifier: Apache-2.0

#include <idfxx/log>
#include <idfxx/rmt>
#include <idfxx/sched>

#include <array>
#include <chrono>
#include <cstdint>

using namespace quanta::frequency_literals;
using namespace std::chrono_literals;
using idfxx::rmt::level;
using idfxx::rmt::symbol;
using idfxx::rmt::to_ticks;

static constexpr idfxx::log::logger logger{"example"};

// The data pin of the LED: the on-board addressable LED of Espressif's DevKit boards. Change it to
// match your board.
#if CONFIG_IDF_TARGET_ESP32S3
static constexpr auto led_pin = idfxx::gpio_38; // ESP32-S3-DevKitC-1 v1.1 (v1.0 uses GPIO 48)
#elif CONFIG_IDF_TARGET_ESP32S2
static constexpr auto led_pin = idfxx::gpio_18;
#elif CONFIG_IDF_TARGET_ESP32
static constexpr auto led_pin = idfxx::gpio_18; // the ESP32 DevKits have no such LED: connect one
#else
static constexpr auto led_pin = idfxx::gpio_8; // ESP32-C3, ESP32-C6 and ESP32-H2 DevKits
#endif

// A WS2812 LED takes 24 bits: green, then red, then blue, most significant bit first.
struct color {
    const char* name;
    std::array<uint8_t, 3> grb;
};

static constexpr std::array<color, 4> colors{{
    {"red", {0, 32, 0}},
    {"green", {32, 0, 0}},
    {"blue", {0, 0, 32}},
    {"off", {0, 0, 0}},
}};

extern "C" void app_main() {
    // 10 MHz: one tick is 100 ns.
    constexpr auto resolution = 10_MHz;

    idfxx::rmt::tx_channel led({.pin = led_pin, .resolution = resolution});

    // A 0 bit is a short high pulse, and a 1 bit is a long one. to_ticks() checks the timing when
    // the code is compiled: a duration that is not a whole number of ticks does not compile.
    constexpr auto short_pulse = to_ticks(300ns, resolution);
    constexpr auto long_pulse = to_ticks(900ns, resolution);
    idfxx::rmt::bytes_encoder ws2812({
        .bit0 = symbol{level::high, short_pulse, level::low, long_pulse},
        .bit1 = symbol{level::high, long_pulse, level::low, short_pulse},
        .msb_first = true,
    });

    logger.info("Driving a WS2812 LED on {}", led_pin);
    while (true) {
        for (const auto& c : colors) {
            logger.info("LED {}", c.name);
            // transmit() returns when the 24 bits are sent. The line then stays low, and the LED
            // shows the new color once it has been low for 50 us.
            led.transmit(ws2812, c.grb);
            idfxx::delay(500ms);
        }
    }
}

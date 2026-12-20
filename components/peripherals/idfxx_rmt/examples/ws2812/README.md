# WS2812

Cycles an addressable WS2812 RGB LED through red, green, blue and off with an RMT TX channel.

## What it demonstrates

- Creating an `idfxx::rmt::tx_channel` with a 10 MHz resolution
- Converting the WS2812 bit timing to ticks with `idfxx::rmt::to_ticks()`, which checks it when the
  code is compiled
- Encoding each color byte with an `idfxx::rmt::bytes_encoder`: a short high pulse for a 0 bit and
  a long one for a 1 bit, most significant bit first
- Sending each color with `transmit()`, which returns when the transmission is complete

The example uses the exception-based API (`CONFIG_COMPILER_CXX_EXCEPTIONS=y` in
`sdkconfig.defaults`).

## Hardware required

- An ESP32-series development board
- A WS2812 (or WS2812B, SK6812 in RGB mode) addressable LED

Many Espressif DevKit boards have one on board. The example uses the pin that ESP-IDF's blink
example uses for each target's DevKit:

| Target | Pin |
|--------|-----|
| ESP32-S3 | GPIO 38 (ESP32-S3-DevKitC-1 v1.1; v1.0 uses GPIO 48) |
| ESP32-S2 | GPIO 18 |
| ESP32-C3, ESP32-C6, ESP32-H2 | GPIO 8 |
| ESP32 | GPIO 18 (no on-board LED) |

For an external LED, connect its data input to the pin, and power it from 5 V or 3.3 V as its
datasheet allows. To use a different pin, change `led_pin` in `main/main.cpp`.

## How to use

Create a project from this example:

```bash
idf.py create-project-from-example "cleishm/idfxx_rmt:ws2812"
cd ws2812
```

Then build and flash it, then watch the serial output:

```bash
idf.py set-target esp32s3
idf.py -p PORT flash monitor
```

Replace `esp32s3` with your target and `PORT` with your board's serial port. Press `Ctrl-]` to exit
the monitor.

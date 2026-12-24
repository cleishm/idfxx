// SPDX-License-Identifier: Apache-2.0

// Low-power duty-cycled LoRa listener with listen-before-talk beaconing.
//
// Demonstrates the event-driven, asynchronous radio API:
//   * an event_loop receives rx_done / cad_done,
//   * start_listening(radio.rx_duty_cycle_for()) puts the radio in periodic
//     low-power listen with windows computed from the modulation. The listen
//     ends when a packet arrives, so the main loop starts it again,
//   * channel_busy (blocking CAD) gates each transmit (listen-before-talk),
//   * start_transmit sends a beacon without blocking and returns a future.
//     The example waits on the future with a watchdog timeout based on the
//     packet's time-on-air.

#include <idfxx/event>
#include <idfxx/event_group>
#include <idfxx/gpio>
#include <idfxx/log>
#include <idfxx/radio/sx126x>
#include <idfxx/sched>
#include <idfxx/spi/master>

#include <array>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <span>
#include <string_view>

using namespace quanta::electro_literals;
using namespace quanta::frequency_literals;
using namespace std::chrono_literals;

static constexpr idfxx::log::logger logger{"dutycycle"};

// Pin assignments. Change them to match your board (Heltec WiFi LoRa 32 V3
// layout).
static constexpr auto PIN_MOSI = idfxx::gpio_10;
static constexpr auto PIN_MISO = idfxx::gpio_11;
static constexpr auto PIN_SCLK = idfxx::gpio_9;
static constexpr auto PIN_CS = idfxx::gpio_8;
static constexpr auto PIN_BUSY = idfxx::gpio_13;
static constexpr auto PIN_DIO1 = idfxx::gpio_14;
static constexpr auto PIN_NRESET = idfxx::gpio_12;

// Carrier frequency. Use one that your region allows and that your antenna is
// built for (for example 868_MHz in Europe).
static constexpr auto FREQUENCY = 915_MHz;

// The SX126x restarts its TCXO on every wake from sleep. Sleep windows must
// be long enough to be worth that transition.
static constexpr auto TCXO_STARTUP = 5ms;

// A long preamble (64 symbols ≈ 262 ms at SF9/BW125) allows the receiver to
// sleep between listen windows. The radio only has to detect the end of the
// preamble. Senders therefore use more air-time, and the listener uses less
// power.
static constexpr idfxx::radio::lora_modulation MODULATION{
    .sf = idfxx::radio::spreading_factor::sf9,
    .bw = idfxx::radio::bandwidth::bw_125,
    .cr = idfxx::radio::coding_rate::cr_4_5,
};
static constexpr idfxx::radio::lora_packet_params PACKET_PARAMS{.preamble_length = 64};

// How long to stay in duty-cycled listen between beacon attempts.
static constexpr auto LISTEN_INTERVAL = 5s;

// Slack added to the beacon's time-on-air when sizing the transmit watchdog.
static constexpr auto TX_WATCHDOG_SLACK = 500ms;

// Tells the main loop that a packet has ended the listen.
enum class listen_event : uint32_t { ended = 1u << 0 };
template<>
inline constexpr bool idfxx::enable_flags_operators<listen_event> = true;

extern "C" void app_main() {
    try {
        idfxx::gpio::install_isr_service();

        idfxx::spi::bus_config bus_cfg{};
        bus_cfg.mosi = PIN_MOSI;
        bus_cfg.miso = PIN_MISO;
        bus_cfg.sclk = PIN_SCLK;
        idfxx::spi::master_bus bus(
            idfxx::spi::host_device::spi2, idfxx::spi::dma_chan::ch_auto, bus_cfg
        );

        // The radio posts rx_done / cad_done on this loop's task.
        idfxx::event_loop loop({.name = "radio_evt", .stack_size = 4096, .priority = 5});

        idfxx::radio::sx126x radio(
            bus,
            {
                .variant = idfxx::radio::sx126x::chip_variant::sx1262,
                .cs = PIN_CS,
                .busy = PIN_BUSY,
                .dio1 = PIN_DIO1,
                .nreset = PIN_NRESET,
                // The Heltec V3 drives a TCXO from DIO3. The chip needs it
                // to lock. Verify the voltage for your board.
                .tcxo =
                    idfxx::radio::sx126x::tcxo_config{.voltage = 1800_mV, .startup = TCXO_STARTUP},
                .loop = &loop,
            }
        );

        radio.configure({
            .frequency = FREQUENCY,
            .output_power = 14_dBm,
            .modulation = MODULATION,
            .packet_params = PACKET_PARAMS,
        });

        // ---- Event listeners (dispatched on the loop's task) ----
        idfxx::event_group<listen_event> listen;
        std::array<uint8_t, 256> rx_buf{};
        loop.listener_add(idfxx::radio::rx_done, [&](const idfxx::radio::rx_info&) {
            // Pair the read bytes with the rx_info that read_received returns.
            // After the receive FIFO overflows, the event's payload can describe
            // an older packet than that one.
            if (auto r = radio.try_read_received(rx_buf)) {
                std::string_view sv{reinterpret_cast<const char*>(rx_buf.data()), r->length};
                logger.info("rx [{}B rssi={} snr={}]: {}", r->length, r->rssi, r->snr, sv);
            }
            listen.set(listen_event::ended);
        });
        // A packet that arrives but is not received ends the listen too.
        loop.listener_add(idfxx::radio::crc_error, [&](auto&&...) {
            logger.warn("rx: packet lost");
            listen.set(listen_event::ended);
        });
        loop.listener_add(idfxx::radio::cad_done, [](const idfxx::radio::cad_info& ci) {
            logger.info("cad_done: channel {}", ci.detected ? "busy" : "clear");
        });

        // Listen/sleep windows that are guaranteed to detect any packet that
        // uses the configured preamble (~58 ms listen / ~197 ms sleep at
        // SF9/BW125). The radio adds its TCXO start-up time to the minimum
        // worthwhile sleep. nullopt means that duty-cycling is infeasible, and
        // start_listening then falls back to continuous receive.
        const auto duty_cycle = radio.rx_duty_cycle_for();
        if (duty_cycle) {
            logger.info(
                "duty-cycle listener on {}: listen {}us / sleep {}us",
                FREQUENCY,
                duty_cycle->rx_period.count(),
                duty_cycle->sleep_period.count()
            );
        } else {
            logger.info(
                "duty-cycling infeasible for this modulation — listening continuously on {}",
                FREQUENCY
            );
        }

        uint32_t counter = 0;
        std::array<char, 32> tx_buf{};
        while (true) {
            // Low-power periodic listen for a while. Packets are reported through
            // rx_done. Each packet ends the listen, so start it again.
            const auto listen_end = std::chrono::steady_clock::now() + LISTEN_INTERVAL;
            do {
                listen.clear(listen_event::ended);
                radio.start_listening(duty_cycle);
            } while (listen.try_wait_until(listen_event::ended, listen_end));

            // Stop listening and check the channel before transmitting (LBT).
            radio.standby();
            if (radio.channel_busy()) {
                logger.info("channel busy — deferring beacon");
                continue;
            }

            // Channel clear: send a beacon without blocking, then wait on its
            // future with a watchdog timeout based on the air-time.
            int n = std::snprintf(tx_buf.data(), tx_buf.size(), "beacon %04" PRIu32, counter++);
            if (n <= 0) {
                continue;
            }
            const std::string_view text{tx_buf.data(), static_cast<size_t>(n)};

            auto tx = radio.start_transmit(std::as_bytes(std::span{text}));
            logger.info("beacon tx started: {}", text);

            const auto watchdog = radio.time_on_air(text.size()) + TX_WATCHDOG_SLACK;
            if (!tx.try_wait_for(watchdog)) {
                // The transmit never reported done. Recover the driver from its
                // "busy" state so that the next cycle can proceed.
                logger.warn("tx watchdog expired — recovering to standby");
                radio.standby();
            }
        }
    } catch (const std::system_error& e) {
        logger.error("radio error: {}", e.what());
    }

    while (true) {
        idfxx::delay(1h);
    }
}

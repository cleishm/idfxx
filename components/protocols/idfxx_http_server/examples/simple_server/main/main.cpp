// SPDX-License-Identifier: Apache-2.0

#include <idfxx/event>
#include <idfxx/http/server>
#include <idfxx/log>
#include <idfxx/netif>
#include <idfxx/nvs>
#include <idfxx/sched>
#include <idfxx/wifi>

#include <atomic>
#include <chrono>
#include <format>

using namespace std::chrono_literals;

static constexpr idfxx::log::logger logger{"example"};

// Change these to match your network
static constexpr auto WIFI_SSID = "MyNetwork";
static constexpr auto WIFI_PASSWORD = "MyPassword";

static std::atomic<uint32_t> request_count{0};

static void register_routes(idfxx::http::server& srv) {
    // GET /api/status — JSON status response
    srv.on_get("/api/status", [](idfxx::http::request& req) -> idfxx::result<void> {
        auto count = request_count.fetch_add(1) + 1;
        req.set_content_type("application/json");
        req.send(std::format(R"({{"status":"ok","requests":{}}})", count));
        return {};
    });

    // GET /hello?name=... — greeting using a query parameter
    srv.on_get("/hello", [](idfxx::http::request& req) -> idfxx::result<void> {
        auto name = req.query_param("name").value_or("world");
        req.set_content_type("text/plain");
        req.send(std::format("Hello, {}!\n", name));
        return {};
    });

    // POST /echo — echoes the request body back
    srv.on_post("/echo", [](idfxx::http::request& req) -> idfxx::result<void> {
        // The client chooses the size of the body, so limit what the board accepts
        constexpr size_t max_size = 4096;
        if (req.content_length() > max_size) {
            req.handle_error(idfxx::http::status_code::content_too_large);
            return {};
        }
        auto body = req.read_body(max_size);
        logger.info("Echoing {} bytes", body.size());
        req.set_content_type("text/plain");
        req.send(body);
        return {};
    });
}

extern "C" void app_main() {
    try {
        // --- Prerequisites ---
        // Wi-Fi stores its settings in NVS. Erase NVS if it is full or has a newer format.
        try {
            idfxx::nvs::flash::init();
        } catch (const std::system_error& e) {
            if (e.code() != idfxx::nvs::errc::no_free_pages &&
                e.code() != idfxx::nvs::errc::new_version_found) {
                throw;
            }
            idfxx::nvs::flash::erase();
            idfxx::nvs::flash::init();
        }
        idfxx::event_loop::create_system();
        idfxx::netif::init();
        auto sta_netif = idfxx::wifi::make_sta_netif();

        // --- Register event listeners ---
        auto& loop = idfxx::event_loop::system();

        loop.listener_add(idfxx::netif::sta_got_ip4, [](const idfxx::netif::ip4_event_data& info) {
            logger.info("Got IP: {}", info.ip4.ip);
            logger.info("Open http://{}/hello?name=esp32 in your browser", info.ip4.ip);
        });

        loop.listener_add(
            idfxx::wifi::sta_disconnected, [](const idfxx::wifi::disconnected_event_data& info) {
                logger.warn("Disconnected (reason: {}), reconnecting...", info.reason);
                if (auto r = idfxx::wifi::try_connect(); !r) {
                    logger.error("Reconnect failed: {}", r.error().message());
                }
            }
        );

        // --- Connect to Wi-Fi ---
        idfxx::wifi::init();
        idfxx::wifi::set_roles(idfxx::wifi::role::sta);
        idfxx::wifi::set_sta_config({
            .ssid = WIFI_SSID,
            .password = WIFI_PASSWORD,
            .auth_threshold = idfxx::wifi::auth_mode::wpa2_psk,
        });
        idfxx::wifi::start();
        idfxx::wifi::connect();

        logger.info("Connecting to {}...", WIFI_SSID);

        // --- Start HTTP server (listens on all interfaces once they are up) ---
        idfxx::http::server srv({.server_port = 80});
        register_routes(srv);
        logger.info("HTTP server started on port 80");

        // --- Server runs until srv goes out of scope ---
        while (true) {
            idfxx::delay(1h);
        }

    } catch (const std::system_error& e) {
        logger.error("Error: {}", e.what());
    }
}

// SPDX-License-Identifier: Apache-2.0

#include "sdkconfig.h"

#include <idfxx/chip>
#include <idfxx/hex>
#include <idfxx/log>
#include <idfxx/mac>

#include <soc/soc_caps.h>

static constexpr idfxx::log::logger logger{"example"};

extern "C" void app_main() {
    // --- Chip Information ---
    logger.info("=== Chip Information ===");

    auto info = idfxx::chip_info::get();
    logger.info("Model:    {}", info.model());
    logger.info("Cores:    {}", info.cores());
    logger.info("Revision: {}.{}", info.major_revision(), info.minor_revision());

    auto features = info.features();
    logger.info("Wi-Fi:          {}", features.contains(idfxx::chip_feature::wifi));
    logger.info("BLE:            {}", features.contains(idfxx::chip_feature::ble));
    logger.info("BT Classic:     {}", features.contains(idfxx::chip_feature::bt_classic));
    logger.info("IEEE 802.15.4:  {}", features.contains(idfxx::chip_feature::ieee802154));
    logger.info("Embedded flash: {}", features.contains(idfxx::chip_feature::embedded_flash));
    logger.info("Embedded PSRAM: {}", features.contains(idfxx::chip_feature::embedded_psram));

    // --- MAC Addresses ---
    logger.info("=== MAC Addresses ===");

    auto base = idfxx::base_mac_address();
    logger.info("Base MAC:      {}", base);

#if SOC_WIFI_SUPPORTED
    auto wifi_sta = idfxx::read_mac(idfxx::mac_type::wifi_sta);
    logger.info("Wi-Fi STA MAC: {}", wifi_sta);

    auto wifi_ap = idfxx::read_mac(idfxx::mac_type::wifi_softap);
    logger.info("Wi-Fi AP MAC:  {}", wifi_ap);
#endif

#if CONFIG_ESP_MAC_ADDR_UNIVERSE_BT
    auto bt = idfxx::read_mac(idfxx::mac_type::bt);
    logger.info("BT MAC:        {}", bt);
#endif

    auto eth = idfxx::read_mac(idfxx::mac_type::ethernet);
    logger.info("Ethernet MAC:  {}", eth);

#if SOC_IEEE802154_SUPPORTED
    auto ieee802154 = idfxx::ieee802154_address();
    logger.info("802.15.4 addr: {}", ieee802154);
#endif

    // Format the raw bytes of a MAC address
    logger.info(
        "Base MAC bytes: {}",
        idfxx::hex(base.bytes(), {.separator = " ", .letter_case = idfxx::hex_case::upper})
    );

    logger.info("Done!");
}

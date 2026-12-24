// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Chris Leishman

#include <idfxx/detail/cv_wait.hpp>
#include <idfxx/sched>
#include <idfxx/wifi>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <esp_idf_version.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

namespace {
const char* TAG = "idfxx::wifi";
}

namespace idfxx::wifi {

// =============================================================================
// Internal helpers
// =============================================================================

static result<void> check(esp_err_t err, const char* what) {
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "%s: %s", what, esp_err_to_name(err));
        return wifi_error(err);
    }
    return {};
}

namespace {

// Calls that end the station's connection also end each try_connect(timeout) wait. The driver does
// not always report a disconnect while it connects, so the waits cannot rely on a sta_disconnected
// event. The sta_stop event is no help either: one from an earlier stop() can arrive after a later
// wait starts.
//
// try_disconnect() ends the waits before it calls the driver, so that a wait does not connect again
// after the driver disconnects. try_stop() and try_set_roles() end them after the driver call
// succeeds. A connect call fails after those calls.
struct connect_waits {
    std::mutex mutex;
    std::condition_variable cv;
    uint32_t generation = 0;
    esp_err_t ended_with = ESP_OK;
};

connect_waits& waits() {
    static connect_waits w;
    return w;
}

void end_connect_waits(esp_err_t err) {
    auto& w = waits();
    {
        std::lock_guard lock(w.mutex);
        ++w.generation;
        w.ended_with = err;
    }
    w.cv.notify_all();
}

} // namespace

// Trampolines bridging ESP-IDF callback signatures to the typed callbacks.
// ESP-IDF holds a single global registration for each, so a single stored
// user callback matches the underlying semantics. An exception thrown by a
// callback is logged and otherwise ignored.
//
// The trampolines run on the Wi-Fi task. Another task may replace or clear the
// callbacks at the same time. Each trampoline takes one snapshot of the stored
// callback (and context), and skips the call if the callback has been cleared.
// The stored context is passed to the callback in place of ESP-IDF's, so a
// callback is never paired with another callback's context.
template<typename Cb>
class callback_slot {
public:
    void store(Cb cb, void* ctx) {
        taskENTER_CRITICAL(&_mux);
        _cb = cb;
        _ctx = ctx;
        taskEXIT_CRITICAL(&_mux);
    }

    [[nodiscard]] std::pair<Cb, void*> load() {
        taskENTER_CRITICAL(&_mux);
        std::pair<Cb, void*> snapshot{_cb, _ctx};
        taskEXIT_CRITICAL(&_mux);
        return snapshot;
    }

private:
    portMUX_TYPE _mux = portMUX_INITIALIZER_UNLOCKED;
    Cb _cb = nullptr;
    void* _ctx = nullptr;
};

static std::atomic<promiscuous_rx_cb> s_promiscuous_cb = nullptr;
static void promiscuous_trampoline(void* buf, wifi_promiscuous_pkt_type_t type) {
    auto cb = s_promiscuous_cb.load();
    if (cb == nullptr) {
        return;
    }
    invoke_guarded(TAG, "Promiscuous callback", [&] {
        cb(static_cast<const wifi_promiscuous_pkt_t*>(buf),
           static_cast<promiscuous_pkt_type>(type));
    });
}

static callback_slot<vendor_ie_cb> s_vendor_ie_cb;
static void vendor_ie_trampoline(
    void* /*idf_ctx*/,
    wifi_vendor_ie_type_t type,
    const uint8_t sa[6],
    const vendor_ie_data_t* vnd_ie,
    int rssi
) {
    auto [cb, ctx] = s_vendor_ie_cb.load();
    if (cb == nullptr) {
        return;
    }
    mac_address mac;
    std::memcpy(mac.data(), sa, 6);
    // The element size is its ID and length bytes plus the value of the length byte
    idfxx::byte_view ie;
    if (vnd_ie != nullptr) {
        ie = idfxx::byte_view{static_cast<const void*>(vnd_ie), size_t{2} + vnd_ie->length};
    }
    invoke_guarded(TAG, "Vendor IE callback", [&] {
        cb(ctx, static_cast<vendor_ie_type>(type), mac, ie, quanta::electro::dbm{rssi});
    });
}

static callback_slot<csi_rx_cb> s_csi_cb;
static void csi_trampoline(void* /*idf_ctx*/, wifi_csi_info_t* info) {
    auto [cb, ctx] = s_csi_cb.load();
    if (cb == nullptr) {
        return;
    }
    invoke_guarded(TAG, "CSI callback", [&] { cb(ctx, info); });
}

// The contents of a fixed-size driver string field: up to its first NUL, or the whole field when
// the value fills it (a 32-byte SSID or a 64-digit hex PSK has no terminator).
template<size_t N>
static std::string field_string(const uint8_t (&field)[N]) {
    const auto* chars = reinterpret_cast<const char*>(field);
    return std::string(chars, strnlen(chars, N));
}

static ap_record from_idf_record(const wifi_ap_record_t& r) {
    ap_record record;
    std::memcpy(record.bssid.data(), r.bssid, 6);
    record.ssid = field_string(r.ssid);
    record.rssi = quanta::electro::dbm{r.rssi};
    record.primary_channel = r.primary;
    record.second = r.second == WIFI_SECOND_CHAN_NONE
        ? std::nullopt
        : std::optional(static_cast<second_channel>(r.second));
    record.authmode = static_cast<auth_mode>(r.authmode);
    record.pairwise_cipher = static_cast<cipher_type>(r.pairwise_cipher);
    record.group_cipher = static_cast<cipher_type>(r.group_cipher);
    record.phy_11b = r.phy_11b;
    record.phy_11g = r.phy_11g;
    record.phy_11n = r.phy_11n;
    record.phy_lr = r.phy_lr;
    record.phy_11a = r.phy_11a;
    record.phy_11ac = r.phy_11ac;
    record.phy_11ax = r.phy_11ax;
    record.wps = r.wps;
    record.ftm_responder = r.ftm_responder;
    record.ftm_initiator = r.ftm_initiator;
    record.country.start_channel = r.country.schan;
    record.country.num_channels = r.country.nchan;
    record.country.max_tx_power = quanta::electro::dbm{r.country.max_tx_power};
    record.country.policy = static_cast<country_policy>(r.country.policy);
    std::memcpy(record.country.cc.data(), r.country.cc, 3);
#if SOC_WIFI_SUPPORT_5G
    record.country.channels_5g = flags<channel_5g>(r.country.wifi_5g_channel_mask);
#endif
    record.he_ap.bss_color = r.he_ap.bss_color;
    record.he_ap.partial_bss_color = r.he_ap.partial_bss_color;
    record.he_ap.bss_color_disabled = r.he_ap.bss_color_disabled;
    record.he_ap.bssid_index = r.he_ap.bssid_index;
    record.bw = static_cast<bandwidth>(r.bandwidth);
    record.vht_ch_freq1 = r.vht_ch_freq1;
    record.vht_ch_freq2 = r.vht_ch_freq2;
    return record;
}

static wifi_scan_config_t to_idf_scan_config(const scan_config& cfg) {
    wifi_scan_config_t idf_cfg{};
    if (!cfg.ssid.empty()) {
        // The scan config takes a non-const pointer but doesn't modify it.
        idf_cfg.ssid = const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(cfg.ssid.c_str()));
    }
    idf_cfg.channel = cfg.channel;
    idf_cfg.show_hidden = cfg.show_hidden;
    idf_cfg.scan_type = static_cast<wifi_scan_type_t>(cfg.scan_type);
    return idf_cfg;
}

static country_config from_idf_country(const wifi_country_t& c) {
    country_config cfg;
    std::memcpy(cfg.cc.data(), c.cc, 3);
    cfg.start_channel = c.schan;
    cfg.num_channels = c.nchan;
    cfg.max_tx_power = quanta::electro::dbm{c.max_tx_power};
    cfg.policy = static_cast<country_policy>(c.policy);
#if SOC_WIFI_SUPPORT_5G
    cfg.channels_5g = flags<channel_5g>(c.wifi_5g_channel_mask);
#endif
    return cfg;
}

static wifi_country_t to_idf_country(const country_config& cfg) {
    wifi_country_t c{};
    std::memcpy(c.cc, cfg.cc.data(), 3);
    c.schan = cfg.start_channel;
    c.nchan = cfg.num_channels;
    c.max_tx_power = static_cast<int8_t>(cfg.max_tx_power.count());
    c.policy = static_cast<wifi_country_policy_t>(cfg.policy);
#if SOC_WIFI_SUPPORT_5G
    c.wifi_5g_channel_mask = to_underlying(cfg.channels_5g);
#endif
    return c;
}

static sta_info from_idf_sta_info(const wifi_sta_info_t& s) {
    sta_info info;
    std::memcpy(info.mac.data(), s.mac, 6);
    info.rssi = quanta::electro::dbm{s.rssi};
    info.phy_11b = s.phy_11b;
    info.phy_11g = s.phy_11g;
    info.phy_11n = s.phy_11n;
    info.phy_lr = s.phy_lr;
    info.phy_11a = s.phy_11a;
    info.phy_11ac = s.phy_11ac;
    info.phy_11ax = s.phy_11ax;
    return info;
}

#if !SOC_WIFI_HE_SUPPORT
static wifi_csi_config_t to_idf_csi_config(const csi_config& cfg) {
    wifi_csi_config_t c{};
    c.lltf_en = cfg.lltf_en;
    c.htltf_en = cfg.htltf_en;
    c.stbc_htltf2_en = cfg.stbc_htltf2_en;
    c.ltf_merge_en = cfg.ltf_merge_en;
    c.channel_filter_en = cfg.channel_filter_en;
    c.manu_scale = cfg.manu_scale;
    c.shift = cfg.shift;
    c.dump_ack_en = cfg.dump_ack_en;
    return c;
}

static csi_config from_idf_csi_config(const wifi_csi_config_t& c) {
    csi_config cfg;
    cfg.lltf_en = c.lltf_en;
    cfg.htltf_en = c.htltf_en;
    cfg.stbc_htltf2_en = c.stbc_htltf2_en;
    cfg.ltf_merge_en = c.ltf_merge_en;
    cfg.channel_filter_en = c.channel_filter_en;
    cfg.manu_scale = c.manu_scale;
    cfg.shift = c.shift;
    cfg.dump_ack_en = c.dump_ack_en;
    return cfg;
}

// The driver documents a shift of 0 to 15 bits and does not check it.
static bool csi_config_in_range(const csi_config& cfg) {
    return cfg.shift <= 15;
}
#elif SOC_WIFI_MAC_VERSION_NUM == 3
static wifi_csi_config_t to_idf_csi_config(const csi_config& cfg) {
    wifi_csi_config_t c{};
    c.enable = cfg.enable;
    c.acquire_csi_legacy = cfg.acquire_csi_legacy;
    c.acquire_csi_force_lltf = cfg.acquire_csi_force_lltf;
    c.acquire_csi_ht20 = cfg.acquire_csi_ht20;
    c.acquire_csi_ht40 = cfg.acquire_csi_ht40;
    c.acquire_csi_vht = cfg.acquire_csi_vht;
    c.acquire_csi_su = cfg.acquire_csi_su;
    c.acquire_csi_mu = cfg.acquire_csi_mu;
    c.acquire_csi_dcm = cfg.acquire_csi_dcm;
    c.acquire_csi_beamformed = cfg.acquire_csi_beamformed;
    c.acquire_csi_he_stbc_mode = cfg.acquire_csi_he_stbc_mode;
    c.val_scale_cfg = cfg.val_scale_cfg;
    c.dump_ack_en = cfg.dump_ack_en;
    c.lltf_bit_mode = cfg.lltf_bit_mode;
    return c;
}

static csi_config from_idf_csi_config(const wifi_csi_config_t& c) {
    csi_config cfg;
    cfg.enable = c.enable;
    cfg.acquire_csi_legacy = c.acquire_csi_legacy;
    cfg.acquire_csi_force_lltf = c.acquire_csi_force_lltf;
    cfg.acquire_csi_ht20 = c.acquire_csi_ht20;
    cfg.acquire_csi_ht40 = c.acquire_csi_ht40;
    cfg.acquire_csi_vht = c.acquire_csi_vht;
    cfg.acquire_csi_su = c.acquire_csi_su;
    cfg.acquire_csi_mu = c.acquire_csi_mu;
    cfg.acquire_csi_dcm = c.acquire_csi_dcm;
    cfg.acquire_csi_beamformed = c.acquire_csi_beamformed;
    cfg.acquire_csi_he_stbc_mode = c.acquire_csi_he_stbc_mode;
    cfg.val_scale_cfg = c.val_scale_cfg;
    cfg.dump_ack_en = c.dump_ack_en;
    cfg.lltf_bit_mode = c.lltf_bit_mode;
    return cfg;
}

// The driver stores the numeric fields in narrow bit-fields without checking them. The scale field
// has 4 bits, but the driver documents only the values 0 to 8.
static bool csi_config_in_range(const csi_config& cfg) {
    return from_idf_csi_config(to_idf_csi_config(cfg)) == cfg && cfg.val_scale_cfg <= 8;
}
#else
static wifi_csi_config_t to_idf_csi_config(const csi_config& cfg) {
    wifi_csi_config_t c{};
    c.enable = cfg.enable;
    c.acquire_csi_legacy = cfg.acquire_csi_legacy;
    c.acquire_csi_ht20 = cfg.acquire_csi_ht20;
    c.acquire_csi_ht40 = cfg.acquire_csi_ht40;
    c.acquire_csi_su = cfg.acquire_csi_su;
    c.acquire_csi_mu = cfg.acquire_csi_mu;
    c.acquire_csi_dcm = cfg.acquire_csi_dcm;
    c.acquire_csi_beamformed = cfg.acquire_csi_beamformed;
    c.acquire_csi_he_stbc = cfg.acquire_csi_he_stbc;
    c.val_scale_cfg = cfg.val_scale_cfg;
    c.dump_ack_en = cfg.dump_ack_en;
    return c;
}

static csi_config from_idf_csi_config(const wifi_csi_config_t& c) {
    csi_config cfg;
    cfg.enable = c.enable;
    cfg.acquire_csi_legacy = c.acquire_csi_legacy;
    cfg.acquire_csi_ht20 = c.acquire_csi_ht20;
    cfg.acquire_csi_ht40 = c.acquire_csi_ht40;
    cfg.acquire_csi_su = c.acquire_csi_su;
    cfg.acquire_csi_mu = c.acquire_csi_mu;
    cfg.acquire_csi_dcm = c.acquire_csi_dcm;
    cfg.acquire_csi_beamformed = c.acquire_csi_beamformed;
    cfg.acquire_csi_he_stbc = c.acquire_csi_he_stbc;
    cfg.val_scale_cfg = c.val_scale_cfg;
    cfg.dump_ack_en = c.dump_ack_en;
    return cfg;
}

// The driver stores the numeric fields in narrow bit-fields without checking them.
static bool csi_config_in_range(const csi_config& cfg) {
    return from_idf_csi_config(to_idf_csi_config(cfg)) == cfg;
}
#endif

static sta_config from_idf_sta_config(const wifi_sta_config_t& s) {
    sta_config cfg;
    cfg.ssid = field_string(s.ssid);
    cfg.password = field_string(s.password);
    if (s.bssid_set) {
        mac_address bssid;
        std::memcpy(bssid.data(), s.bssid, 6);
        cfg.bssid = bssid;
    }
    cfg.channel = s.channel;
    cfg.scan_method = static_cast<enum scan_method>(s.scan_method);
    cfg.sort_method = static_cast<enum sort_method>(s.sort_method);
    cfg.auth_threshold = static_cast<auth_mode>(s.threshold.authmode);
    cfg.rssi_threshold = quanta::electro::dbm{s.threshold.rssi};
    cfg.pmf.capable = s.pmf_cfg.capable;
    cfg.pmf.required = s.pmf_cfg.required;
    if (s.listen_interval != 0) { // 0 means the driver default
        cfg.listen_interval = s.listen_interval;
    }
    cfg.rm_enabled = s.rm_enabled;
    cfg.btm_enabled = s.btm_enabled;
    cfg.mbo_enabled = s.mbo_enabled;
    cfg.ft_enabled = s.ft_enabled;
    cfg.owe_enabled = s.owe_enabled;
    cfg.transition_disable = s.transition_disable;
    cfg.sae_pwe_h2e = flags<sae_pwe_method>(static_cast<int>(s.sae_pwe_h2e));
    cfg.sae_pk_mode = static_cast<enum sae_pk_mode>(s.sae_pk_mode);
    cfg.failure_retry_cnt = s.failure_retry_cnt;
    return cfg;
}

static ap_config from_idf_ap_config(const wifi_ap_config_t& a) {
    ap_config cfg;
    if (a.ssid_len != 0) {
        const size_t len = std::min<size_t>(a.ssid_len, sizeof(a.ssid));
        cfg.ssid = std::string(reinterpret_cast<const char*>(a.ssid), len);
    } else {
        // A zero ssid_len means the SSID is NUL-terminated instead
        cfg.ssid = field_string(a.ssid);
    }
    cfg.password = field_string(a.password);
    cfg.channel = a.channel;
    cfg.authmode = static_cast<auth_mode>(a.authmode);
    cfg.ssid_hidden = a.ssid_hidden != 0;
    cfg.max_connection = a.max_connection;
    cfg.beacon_interval = a.beacon_interval;
    cfg.pairwise_cipher = static_cast<cipher_type>(a.pairwise_cipher);
    cfg.ftm_responder = a.ftm_responder;
    cfg.pmf.capable = a.pmf_cfg.capable;
    cfg.pmf.required = a.pmf_cfg.required;
    cfg.sae_pwe_h2e = flags<sae_pwe_method>(static_cast<int>(a.sae_pwe_h2e));
    return cfg;
}

static wifi_ap_config_t to_idf_ap_config(const ap_config& cfg) {
    wifi_ap_config_t a{};
    std::memcpy(a.ssid, cfg.ssid.data(), cfg.ssid.size());
    a.ssid_len = cfg.ssid.size();
    std::memcpy(a.password, cfg.password.data(), cfg.password.size());
    a.channel = cfg.channel;
    a.authmode = static_cast<wifi_auth_mode_t>(cfg.authmode);
    a.ssid_hidden = cfg.ssid_hidden;
    a.max_connection = cfg.max_connection;
    a.beacon_interval = cfg.beacon_interval;
    a.pairwise_cipher = static_cast<wifi_cipher_type_t>(cfg.pairwise_cipher);
    a.ftm_responder = cfg.ftm_responder;
    a.pmf_cfg.capable = cfg.pmf.capable;
    a.pmf_cfg.required = cfg.pmf.required;
    a.sae_pwe_h2e = static_cast<wifi_sae_pwe_method_t>(cfg.sae_pwe_h2e.bits);
    return a;
}

static result<std::vector<ap_record>> get_scan_results() {
    uint16_t ap_count = 0;
    auto err = esp_wifi_scan_get_ap_num(&ap_count);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get scan AP count: %s", esp_err_to_name(err));
        return wifi_error(err);
    }

    if (ap_count == 0) {
        return std::vector<ap_record>{};
    }

    std::vector<wifi_ap_record_t> idf_records(ap_count);
    err = esp_wifi_scan_get_ap_records(&ap_count, idf_records.data());
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get scan AP records: %s", esp_err_to_name(err));
        return wifi_error(err);
    }

    std::vector<ap_record> records;
    records.reserve(ap_count);
    for (uint16_t i = 0; i < ap_count; ++i) {
        records.push_back(from_idf_record(idf_records[i]));
    }

    ESP_LOGD(TAG, "Scan found %u access points", ap_count);
    return records;
}

// =============================================================================
// Lifecycle
// =============================================================================

static result<void> apply_uint(int& dst, std::optional<unsigned int> src) {
    if (src && *src > static_cast<unsigned int>(std::numeric_limits<int>::max())) {
        return error(errc::value_too_large);
    }
    if (src) {
        dst = static_cast<int>(*src);
    }
    return {};
}

result<void> try_init(const init_config& cfg) {
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();

    auto r = apply_uint(init_cfg.static_rx_buf_num, cfg.static_rx_buf_num);
    if (!r) {
        return error(r.error());
    }
    r = apply_uint(init_cfg.dynamic_rx_buf_num, cfg.dynamic_rx_buf_num);
    if (!r) {
        return error(r.error());
    }
    r = apply_uint(init_cfg.static_tx_buf_num, cfg.static_tx_buf_num);
    if (!r) {
        return error(r.error());
    }
    r = apply_uint(init_cfg.dynamic_tx_buf_num, cfg.dynamic_tx_buf_num);
    if (!r) {
        return error(r.error());
    }
    r = apply_uint(init_cfg.cache_tx_buf_num, cfg.cache_tx_buf_num);
    if (!r) {
        return error(r.error());
    }
    r = apply_uint(init_cfg.rx_ba_win, cfg.rx_ba_win);
    if (!r) {
        return error(r.error());
    }

    if (cfg.ampdu_rx_enable) {
        init_cfg.ampdu_rx_enable = *cfg.ampdu_rx_enable;
    }
    if (cfg.ampdu_tx_enable) {
        init_cfg.ampdu_tx_enable = *cfg.ampdu_tx_enable;
    }
    if (cfg.nvs_enable) {
        init_cfg.nvs_enable = *cfg.nvs_enable;
    }

    if (cfg.wifi_task_core_id) {
        init_cfg.wifi_task_core_id = std::to_underlying(*cfg.wifi_task_core_id);
    }

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
    if (cfg.privacy_enhancements) {
        init_cfg.privacy_enhancements = *cfg.privacy_enhancements;
    }
    if (cfg.rmac_auto_reset_interval) {
        if (*cfg.rmac_auto_reset_interval < std::chrono::hours{1} ||
            *cfg.rmac_auto_reset_interval > std::chrono::hours{24}) {
            return wifi_error(ESP_ERR_INVALID_ARG);
        }
        init_cfg.rmac_auto_reset_int = static_cast<uint8_t>(cfg.rmac_auto_reset_interval->count());
    }
#endif

    auto err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to initialize Wi-Fi: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    ESP_LOGD(TAG, "Wi-Fi initialized");
    return {};
}

result<void> try_deinit() {
    return check(esp_wifi_deinit(), "Failed to deinitialize Wi-Fi");
}

result<void> try_start() {
    return check(esp_wifi_start(), "Failed to start Wi-Fi");
}

result<void> try_stop() {
    auto r = check(esp_wifi_stop(), "Failed to stop Wi-Fi");
    if (r) {
        end_connect_waits(ESP_ERR_WIFI_NOT_STARTED);
    }
    return r;
}

result<void> try_restore() {
    return check(esp_wifi_restore(), "Failed to restore Wi-Fi");
}

// =============================================================================
// Roles
// =============================================================================

result<void> try_set_roles(flags<role> roles) {
    auto r =
        check(esp_wifi_set_mode(static_cast<wifi_mode_t>(roles.bits)), "Failed to set Wi-Fi roles");
    if (r && !roles.contains(role::sta)) {
        end_connect_waits(ESP_ERR_WIFI_MODE);
    }
    return r;
}

result<flags<role>> try_get_roles() {
    wifi_mode_t m;
    auto err = esp_wifi_get_mode(&m);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get Wi-Fi roles: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return flags<role>(static_cast<int>(m));
}

// =============================================================================
// Role to wifi_interface_t mapping
// =============================================================================

static wifi_interface_t to_wifi_if(role r) {
    switch (r) {
    case role::sta:
        return WIFI_IF_STA;
    case role::ap:
        return WIFI_IF_AP;
    default:
        return WIFI_IF_STA;
    }
}

// =============================================================================
// STA config
// =============================================================================

result<void> try_set_sta_config(const sta_config& cfg) {
    if (cfg.listen_interval == 0) {
        return error(idfxx::errc::invalid_arg);
    }

    wifi_config_t wifi_cfg{};

    // Both fields may be filled completely, with no terminator: a 32-byte SSID, or a 64-digit hex
    // PSK in place of a passphrase
    if (cfg.ssid.size() > sizeof(wifi_cfg.sta.ssid)) {
        return error(errc::ssid);
    }
    std::memcpy(wifi_cfg.sta.ssid, cfg.ssid.data(), cfg.ssid.size());

    if (cfg.password.size() > sizeof(wifi_cfg.sta.password)) {
        return error(errc::password);
    }
    std::memcpy(wifi_cfg.sta.password, cfg.password.data(), cfg.password.size());

    if (cfg.bssid) {
        wifi_cfg.sta.bssid_set = true;
        std::memcpy(wifi_cfg.sta.bssid, cfg.bssid->data(), 6);
    }

    wifi_cfg.sta.channel = cfg.channel;
    wifi_cfg.sta.scan_method = static_cast<wifi_scan_method_t>(cfg.scan_method);
    wifi_cfg.sta.sort_method = static_cast<wifi_sort_method_t>(cfg.sort_method);
    wifi_cfg.sta.threshold.authmode = static_cast<wifi_auth_mode_t>(cfg.auth_threshold);
    wifi_cfg.sta.threshold.rssi = static_cast<int8_t>(cfg.rssi_threshold.count());
    wifi_cfg.sta.pmf_cfg.capable = cfg.pmf.capable;
    wifi_cfg.sta.pmf_cfg.required = cfg.pmf.required;
    wifi_cfg.sta.listen_interval = cfg.listen_interval.value_or(0); // 0 selects the driver default
    wifi_cfg.sta.rm_enabled = cfg.rm_enabled;
    wifi_cfg.sta.btm_enabled = cfg.btm_enabled;
    wifi_cfg.sta.mbo_enabled = cfg.mbo_enabled;
    wifi_cfg.sta.ft_enabled = cfg.ft_enabled;
    wifi_cfg.sta.owe_enabled = cfg.owe_enabled;
    wifi_cfg.sta.transition_disable = cfg.transition_disable;
    wifi_cfg.sta.sae_pwe_h2e = static_cast<wifi_sae_pwe_method_t>(cfg.sae_pwe_h2e.bits);
    wifi_cfg.sta.sae_pk_mode = static_cast<wifi_sae_pk_mode_t>(cfg.sae_pk_mode);
    wifi_cfg.sta.failure_retry_cnt = cfg.failure_retry_cnt;

    auto err = esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to set Wi-Fi STA config: %s", esp_err_to_name(err));
        return wifi_error(err);
    }

    ESP_LOGD(
        TAG, "Wi-Fi STA configured (SSID: %.*s)", static_cast<int>(cfg.ssid.size()), cfg.ssid.data()
    );
    return {};
}

result<sta_config> try_get_sta_config() {
    wifi_config_t wifi_cfg{};
    auto err = esp_wifi_get_config(WIFI_IF_STA, &wifi_cfg);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get Wi-Fi STA config: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return from_idf_sta_config(wifi_cfg.sta);
}

// =============================================================================
// AP config
// =============================================================================

result<void> try_set_ap_config(const ap_config& cfg) {
    if (cfg.ssid.size() > 32) {
        return error(errc::ssid);
    }
    if (cfg.password.size() > 63) {
        return error(errc::password);
    }

    wifi_config_t wifi_cfg{};
    wifi_cfg.ap = to_idf_ap_config(cfg);

    auto err = esp_wifi_set_config(WIFI_IF_AP, &wifi_cfg);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to set Wi-Fi AP config: %s", esp_err_to_name(err));
        return wifi_error(err);
    }

    ESP_LOGD(
        TAG, "Wi-Fi AP configured (SSID: %.*s)", static_cast<int>(cfg.ssid.size()), cfg.ssid.data()
    );
    return {};
}

result<ap_config> try_get_ap_config() {
    wifi_config_t wifi_cfg{};
    auto err = esp_wifi_get_config(WIFI_IF_AP, &wifi_cfg);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get Wi-Fi AP config: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return from_idf_ap_config(wifi_cfg.ap);
}

result<void> try_deauth_sta(uint16_t aid) {
    return check(esp_wifi_deauth_sta(aid), "Failed to deauth station");
}

result<std::vector<sta_info>> try_get_sta_list() {
    wifi_sta_list_t list{};
    auto err = esp_wifi_ap_get_sta_list(&list);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get station list: %s", esp_err_to_name(err));
        return wifi_error(err);
    }

    std::vector<sta_info> result;
    result.reserve(list.num);
    for (int i = 0; i < list.num; ++i) {
        result.push_back(from_idf_sta_info(list.sta[i]));
    }
    return result;
}

result<uint16_t> try_ap_get_sta_aid(mac_address mac) {
    uint16_t aid = 0;
    auto err = esp_wifi_ap_get_sta_aid(mac.data(), &aid);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get station AID: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return aid;
}

// =============================================================================
// Connect / disconnect
// =============================================================================

result<void> try_connect() {
    return check(esp_wifi_connect(), "Failed to connect Wi-Fi");
}

result<net::ipv4_info> try_connect(std::chrono::milliseconds timeout) {
    struct attempt {
        std::optional<net::ipv4_info> ip;
        std::optional<disconnect_reason> disconnected;
    };
    auto a = std::make_shared<attempt>();
    auto& w = waits();

    auto& loop = event_loop::system();
    auto got_ip =
        loop.try_listener_add(netif::sta_got_ip4, [a, &w](const netif::ip4_event_data& data) {
            {
                std::lock_guard lock(w.mutex);
                a->ip = data.ip4;
            }
            w.cv.notify_all();
        });
    if (!got_ip) {
        return error(got_ip.error());
    }
    event_loop::unique_listener_handle got_ip_guard{*got_ip};

    auto disconnect_listener =
        loop.try_listener_add(sta_disconnected, [a, &w](const disconnected_event_data& data) {
            {
                std::lock_guard lock(w.mutex);
                a->disconnected = data.reason;
            }
            w.cv.notify_all();
        });
    if (!disconnect_listener) {
        return error(disconnect_listener.error());
    }
    event_loop::unique_listener_handle disconnect_guard{*disconnect_listener};

    // A station that already has an address does not report it again
    if (wifi_ap_record_t ap{}; esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        if (auto sta = netif::find_by_key("WIFI_STA_DEF")) {
            if (auto info = sta->get_ipv4_info(); !info.ip.is_any()) {
                return info;
            }
        }
    }

    const auto deadline = idfxx::detail::deadline_after(timeout);

    std::unique_lock lock(w.mutex);
    const auto generation = w.generation;

    // Calls connect with the lock released. If a call that ends the wait runs at the same time, the
    // connect call can reach the driver after it. In that case, disconnect again.
    //
    // A first call fails with ESP_ERR_WIFI_CONN if an attempt is already in progress or the driver
    // is in a bad state. A retry treats it as success: an application listener can have connected
    // again after the same disconnect, and that attempt also reports its result.
    auto connect_once = [&](bool retry) -> result<void> {
        lock.unlock();
        auto err = esp_wifi_connect();
        lock.lock();
        if (w.generation != generation) {
            lock.unlock();
            esp_wifi_disconnect();
            lock.lock();
        }
        if (retry && err == ESP_ERR_WIFI_CONN) {
            ESP_LOGD(TAG, "A connection attempt is already in progress");
            return {};
        }
        return check(err, "Failed to connect Wi-Fi");
    };

    if (auto r = connect_once(false); !r) {
        return error(r.error());
    }

    // A single attempt can fail although a later attempt succeeds. The disconnect reason does not
    // tell such a failure from a wrong password, so try again after each disconnect until the
    // deadline.
    const auto woken = [&] { return a->ip || a->disconnected || w.generation != generation; };
    std::optional<disconnect_reason> last_reason;
    while (true) {
        const bool woke = idfxx::detail::cv_wait_until(w.cv, lock, deadline, woken);
        if (w.generation != generation) {
            ESP_LOGD(TAG, "Stopped waiting for an address: %s", esp_err_to_name(w.ended_with));
            return wifi_error(w.ended_with);
        }
        if (a->ip) {
            return *a->ip;
        }
        if (!woke) {
            break;
        }
        last_reason = std::exchange(a->disconnected, std::nullopt);
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        ESP_LOGD(
            TAG, "Station disconnected (%s), connecting again", to_string(*last_reason).c_str()
        );
        if (auto r = connect_once(true); !r) {
            return error(r.error());
        }
    }
    lock.unlock();

    // Stop the attempt in progress, so that the station does not connect after a failed call.
    // Call the driver directly, so that other waits do not end.
    esp_wifi_disconnect();
    if (last_reason) {
        ESP_LOGW(
            TAG,
            "Timed out waiting for an address, last disconnect reason: %s",
            to_string(*last_reason).c_str()
        );
    } else {
        ESP_LOGD(TAG, "Timed out waiting for an address");
    }
    return wifi_error(ESP_ERR_WIFI_TIMEOUT);
}

result<net::ipv4_info> try_connect_sta(const sta_config& cfg, std::chrono::milliseconds timeout) {
    // The driver restores its mode from NVS at init. Keeping that mode could start an access point
    // from an earlier session, so set the station as the only role instead.
    if (auto r = try_set_roles(role::sta); !r) {
        return error(r.error());
    }
    if (auto r = try_set_sta_config(cfg); !r) {
        return error(r.error());
    }
    if (auto r = try_start(); !r) {
        return error(r.error());
    }
    return try_connect(timeout);
}

result<void> try_disconnect() {
    end_connect_waits(ESP_ERR_WIFI_NOT_CONNECT);
    return check(esp_wifi_disconnect(), "Failed to disconnect Wi-Fi");
}

result<void> try_clear_fast_connect() {
    return check(esp_wifi_clear_fast_connect(), "Failed to clear fast connect");
}

result<uint16_t> try_sta_get_aid() {
    uint16_t aid = 0;
    auto err = esp_wifi_sta_get_aid(&aid);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get STA AID: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return aid;
}

result<enum phy_mode> try_get_negotiated_phymode() {
    wifi_phy_mode_t mode;
    auto err = esp_wifi_sta_get_negotiated_phymode(&mode);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get negotiated PHY mode: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return static_cast<phy_mode>(mode);
}

// =============================================================================
// Scanning
// =============================================================================

result<std::vector<ap_record>> try_scan(const scan_config& cfg) {
    auto idf_cfg = to_idf_scan_config(cfg);
    auto err = esp_wifi_scan_start(&idf_cfg, true /* block */);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to start blocking scan: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return get_scan_results();
}

result<void> try_scan_start(const scan_config& cfg) {
    auto idf_cfg = to_idf_scan_config(cfg);
    return check(
        esp_wifi_scan_start(&idf_cfg, false /* non-blocking */), "Failed to start async scan"
    );
}

result<std::vector<ap_record>> try_scan_get_results() {
    return get_scan_results();
}

result<void> try_scan_stop() {
    return check(esp_wifi_scan_stop(), "Failed to stop scan");
}

result<uint16_t> try_scan_get_ap_num() {
    uint16_t num = 0;
    auto err = esp_wifi_scan_get_ap_num(&num);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get scan AP count: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return num;
}

result<void> try_clear_ap_list() {
    return check(esp_wifi_clear_ap_list(), "Failed to clear AP list");
}

result<void> try_set_scan_parameters(const scan_default_params& params) {
    wifi_scan_default_params_t idf_params{};
    if (params.active_scan_min.count() < 0 || params.active_scan_max.count() < 0 ||
        params.passive_scan.count() < 0 || params.home_chan_dwell_time.count() < 0 ||
        params.home_chan_dwell_time.count() > std::numeric_limits<uint8_t>::max()) {
        return wifi_error(ESP_ERR_INVALID_ARG);
    }
    idf_params.scan_time.active.min = static_cast<uint32_t>(params.active_scan_min.count());
    idf_params.scan_time.active.max = static_cast<uint32_t>(params.active_scan_max.count());
    idf_params.scan_time.passive = static_cast<uint32_t>(params.passive_scan.count());
    idf_params.home_chan_dwell_time = static_cast<uint8_t>(params.home_chan_dwell_time.count());
    return check(esp_wifi_set_scan_parameters(&idf_params), "Failed to set scan parameters");
}

result<scan_default_params> try_get_scan_parameters() {
    wifi_scan_default_params_t idf_params{};
    auto err = esp_wifi_get_scan_parameters(&idf_params);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get scan parameters: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    scan_default_params params;
    params.active_scan_min = std::chrono::milliseconds{idf_params.scan_time.active.min};
    params.active_scan_max = std::chrono::milliseconds{idf_params.scan_time.active.max};
    params.passive_scan = std::chrono::milliseconds{idf_params.scan_time.passive};
    params.home_chan_dwell_time = std::chrono::milliseconds{idf_params.home_chan_dwell_time};
    return params;
}

// =============================================================================
// Power save
// =============================================================================

result<void> try_set_power_save(enum power_save ps) {
    return check(esp_wifi_set_ps(static_cast<wifi_ps_type_t>(ps)), "Failed to set power save mode");
}

result<enum power_save> try_get_power_save() {
    wifi_ps_type_t ps;
    auto err = esp_wifi_get_ps(&ps);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get power save mode: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return static_cast<power_save>(ps);
}

// =============================================================================
// Bandwidth
// =============================================================================

result<void> try_set_bandwidth(enum role iface, enum bandwidth bw) {
    return check(
        esp_wifi_set_bandwidth(to_wifi_if(iface), static_cast<wifi_bandwidth_t>(bw)),
        "Failed to set bandwidth"
    );
}

result<enum bandwidth> try_get_bandwidth(enum role iface) {
    wifi_bandwidth_t bw;
    auto err = esp_wifi_get_bandwidth(to_wifi_if(iface), &bw);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get bandwidth: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return static_cast<bandwidth>(bw);
}

result<void> try_set_bandwidths(enum role iface, const bandwidths_config& bw) {
    wifi_bandwidths_t idf_bw{};
    idf_bw.ghz_2g = static_cast<wifi_bandwidth_t>(bw.ghz_2g);
    idf_bw.ghz_5g = static_cast<wifi_bandwidth_t>(bw.ghz_5g);
    return check(esp_wifi_set_bandwidths(to_wifi_if(iface), &idf_bw), "Failed to set bandwidths");
}

result<bandwidths_config> try_get_bandwidths(enum role iface) {
    wifi_bandwidths_t idf_bw{};
    auto err = esp_wifi_get_bandwidths(to_wifi_if(iface), &idf_bw);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get bandwidths: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    bandwidths_config bw;
    bw.ghz_2g = static_cast<bandwidth>(idf_bw.ghz_2g);
    bw.ghz_5g = static_cast<bandwidth>(idf_bw.ghz_5g);
    return bw;
}

// =============================================================================
// MAC
// =============================================================================

result<void> try_set_mac(enum role iface, mac_address mac) {
    return check(esp_wifi_set_mac(to_wifi_if(iface), mac.data()), "Failed to set MAC address");
}

result<mac_address> try_get_mac(enum role iface) {
    mac_address mac;
    auto err = esp_wifi_get_mac(to_wifi_if(iface), mac.data());
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get MAC address: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return mac;
}

// =============================================================================
// AP info
// =============================================================================

result<ap_record> try_get_ap_info() {
    wifi_ap_record_t idf_record;
    auto err = esp_wifi_sta_get_ap_info(&idf_record);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get AP info: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return from_idf_record(idf_record);
}

// =============================================================================
// Channel
// =============================================================================

result<void> try_set_channel(uint8_t primary, std::optional<enum second_channel> second) {
    auto sc = second ? static_cast<wifi_second_chan_t>(*second) : WIFI_SECOND_CHAN_NONE;
    return check(esp_wifi_set_channel(primary, sc), "Failed to set channel");
}

result<channel_info> try_get_channel() {
    uint8_t primary = 0;
    wifi_second_chan_t second;
    auto err = esp_wifi_get_channel(&primary, &second);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get channel: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return channel_info{
        primary,
        second == WIFI_SECOND_CHAN_NONE ? std::nullopt
                                        : std::optional(static_cast<second_channel>(second)),
    };
}

// =============================================================================
// Country
// =============================================================================

result<void> try_set_country(const country_config& cfg) {
    auto c = to_idf_country(cfg);
    return check(esp_wifi_set_country(&c), "Failed to set country");
}

result<country_config> try_get_country() {
    wifi_country_t c{};
    auto err = esp_wifi_get_country(&c);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get country: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return from_idf_country(c);
}

result<void> try_set_country_code(std::string_view cc, bool ieee80211d_enabled) {
    // The driver takes a pointer without a length, and the view need not be null-terminated. The
    // third character is optional.
    char buf[4]{};
    if (cc.size() < 2 || cc.size() >= sizeof(buf)) {
        return wifi_error(ESP_ERR_INVALID_ARG);
    }
    std::copy(cc.begin(), cc.end(), buf);
    return check(esp_wifi_set_country_code(buf, ieee80211d_enabled), "Failed to set country code");
}

result<std::string> try_get_country_code() {
    char buf[4]{};
    auto err = esp_wifi_get_country_code(buf);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get country code: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return std::string(buf);
}

// =============================================================================
// TX power
// =============================================================================

result<void> try_set_max_tx_power(quanta::electro::centi_dbm power) {
    // The hardware unit is 0.25 dBm (25 centi-dBm). Round to the nearest step.
    const int64_t cdbm = power.count();
    const int64_t quarter_dbm = (cdbm >= 0 ? cdbm + 12 : cdbm - 12) / 25;
    if (quarter_dbm < std::numeric_limits<int8_t>::min() ||
        quarter_dbm > std::numeric_limits<int8_t>::max()) {
        return wifi_error(ESP_ERR_INVALID_ARG);
    }
    return check(
        esp_wifi_set_max_tx_power(static_cast<int8_t>(quarter_dbm)), "Failed to set max TX power"
    );
}

result<quanta::electro::centi_dbm> try_get_max_tx_power() {
    int8_t power = 0;
    auto err = esp_wifi_get_max_tx_power(&power);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get max TX power: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return quanta::electro::centi_dbm(static_cast<int64_t>(power) * 25);
}

// =============================================================================
// RSSI
// =============================================================================

result<void> try_set_rssi_threshold(quanta::electro::dbm threshold) {
    return check(
        esp_wifi_set_rssi_threshold(static_cast<int32_t>(threshold.count())),
        "Failed to set RSSI threshold"
    );
}

result<quanta::electro::dbm> try_get_rssi() {
    int rssi = 0;
    auto err = esp_wifi_sta_get_rssi(&rssi);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get RSSI: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return quanta::electro::dbm{rssi};
}

// =============================================================================
// Protocol
// =============================================================================

result<void> try_set_protocol(enum role iface, flags<protocol> protos) {
    return check(esp_wifi_set_protocol(to_wifi_if(iface), protos.bits), "Failed to set protocol");
}

result<flags<protocol>> try_get_protocol(enum role iface) {
    uint8_t bits = 0;
    auto err = esp_wifi_get_protocol(to_wifi_if(iface), &bits);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get protocol: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return flags<protocol>(bits);
}

result<void> try_set_protocols(enum role iface, const protocols_config& cfg) {
    wifi_protocols_t idf_protos{};
    idf_protos.ghz_2g = cfg.ghz_2g.bits;
    idf_protos.ghz_5g = cfg.ghz_5g.bits;
    return check(esp_wifi_set_protocols(to_wifi_if(iface), &idf_protos), "Failed to set protocols");
}

result<protocols_config> try_get_protocols(enum role iface) {
    wifi_protocols_t idf_protos{};
    auto err = esp_wifi_get_protocols(to_wifi_if(iface), &idf_protos);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get protocols: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    protocols_config cfg;
    cfg.ghz_2g = flags<protocol>(static_cast<uint8_t>(idf_protos.ghz_2g));
    cfg.ghz_5g = flags<protocol>(static_cast<uint8_t>(idf_protos.ghz_5g));
    return cfg;
}

// =============================================================================
// Band
// =============================================================================

result<void> try_set_band(enum band b) {
    return check(esp_wifi_set_band(static_cast<wifi_band_t>(b)), "Failed to set band");
}

result<enum band> try_get_band() {
    wifi_band_t b;
    auto err = esp_wifi_get_band(&b);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get band: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return static_cast<band>(b);
}

result<void> try_set_band_mode(enum band_mode m) {
    return check(
        esp_wifi_set_band_mode(static_cast<wifi_band_mode_t>(m)), "Failed to set band mode"
    );
}

result<enum band_mode> try_get_band_mode() {
    wifi_band_mode_t m;
    auto err = esp_wifi_get_band_mode(&m);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get band mode: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return static_cast<band_mode>(m);
}

// =============================================================================
// Storage
// =============================================================================

result<void> try_set_storage(enum storage s) {
    return check(esp_wifi_set_storage(static_cast<wifi_storage_t>(s)), "Failed to set storage");
}

// =============================================================================
// Inactive time
// =============================================================================

result<void> try_set_inactive_time(enum role iface, std::chrono::seconds timeout) {
    if (timeout.count() < 0 || timeout.count() > std::numeric_limits<uint16_t>::max()) {
        return wifi_error(ESP_ERR_INVALID_ARG);
    }
    return check(
        esp_wifi_set_inactive_time(to_wifi_if(iface), static_cast<uint16_t>(timeout.count())),
        "Failed to set inactive time"
    );
}

result<std::chrono::seconds> try_get_inactive_time(enum role iface) {
    uint16_t sec = 0;
    auto err = esp_wifi_get_inactive_time(to_wifi_if(iface), &sec);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get inactive time: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return std::chrono::seconds{sec};
}

// =============================================================================
// Event mask
// =============================================================================

result<void> try_set_event_mask(flags<event_mask> mask) {
    return check(esp_wifi_set_event_mask(to_underlying(mask)), "Failed to set event mask");
}

result<flags<event_mask>> try_get_event_mask() {
    uint32_t mask = 0;
    auto err = esp_wifi_get_event_mask(&mask);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get event mask: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return flags<event_mask>(mask);
}

// =============================================================================
// Force wakeup
// =============================================================================

result<void> try_force_wakeup_acquire() {
    return check(esp_wifi_force_wakeup_acquire(), "Failed to acquire force wakeup");
}

result<void> try_force_wakeup_release() {
    return check(esp_wifi_force_wakeup_release(), "Failed to release force wakeup");
}

// =============================================================================
// Promiscuous mode
// =============================================================================

result<void> try_set_promiscuous(bool en) {
    return check(esp_wifi_set_promiscuous(en), "Failed to set promiscuous mode");
}

result<bool> try_get_promiscuous() {
    bool en = false;
    auto err = esp_wifi_get_promiscuous(&en);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get promiscuous mode: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return en;
}

result<void> try_set_promiscuous_rx_cb(promiscuous_rx_cb cb) {
    auto res = check(
        esp_wifi_set_promiscuous_rx_cb(cb != nullptr ? promiscuous_trampoline : nullptr),
        "Failed to set promiscuous RX callback"
    );
    if (res) {
        s_promiscuous_cb = cb;
    }
    return res;
}

result<void> try_set_promiscuous_filter(flags<promiscuous_filter> filter) {
    wifi_promiscuous_filter_t f{};
    f.filter_mask = filter.bits;
    return check(esp_wifi_set_promiscuous_filter(&f), "Failed to set promiscuous filter");
}

result<flags<promiscuous_filter>> try_get_promiscuous_filter() {
    wifi_promiscuous_filter_t f{};
    auto err = esp_wifi_get_promiscuous_filter(&f);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get promiscuous filter: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return flags<promiscuous_filter>(f.filter_mask);
}

result<void> try_set_promiscuous_ctrl_filter(flags<promiscuous_ctrl_filter> filter) {
    wifi_promiscuous_filter_t f{};
    f.filter_mask = filter.bits;
    return check(esp_wifi_set_promiscuous_ctrl_filter(&f), "Failed to set promiscuous ctrl filter");
}

result<flags<promiscuous_ctrl_filter>> try_get_promiscuous_ctrl_filter() {
    wifi_promiscuous_filter_t f{};
    auto err = esp_wifi_get_promiscuous_ctrl_filter(&f);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get promiscuous ctrl filter: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return flags<promiscuous_ctrl_filter>(f.filter_mask);
}

// =============================================================================
// Raw 802.11
// =============================================================================

result<void> try_tx_80211(enum role iface, idfxx::byte_view buffer, bool en_sys_seq) {
    return check(
        esp_wifi_80211_tx(to_wifi_if(iface), buffer.data(), buffer.size(), en_sys_seq),
        "Failed to transmit 802.11 frame"
    );
}

result<void> try_register_80211_tx_cb(tx_80211_done_cb cb) {
    return check(esp_wifi_register_80211_tx_cb(cb), "Failed to register 802.11 TX callback");
}

// =============================================================================
// Vendor IE
// =============================================================================

result<void> try_set_vendor_ie(
    bool enable,
    enum vendor_ie_type type,
    enum vendor_ie_id id,
    idfxx::byte_view vnd_ie
) {
    // Header: element ID, length, 3-byte OUI, OUI type (vendor_ie_data_t)
    constexpr size_t header_size = sizeof(vendor_ie_data_t);
    static_assert(header_size == 6);
    if (enable &&
        (vnd_ie.size() < header_size ||
         std::to_integer<uint8_t>(vnd_ie[0]) != WIFI_VENDOR_IE_ELEMENT_ID ||
         vnd_ie.size() != 2 + std::to_integer<size_t>(vnd_ie[1]))) {
        return error(idfxx::errc::invalid_arg);
    }
    return check(
        esp_wifi_set_vendor_ie(
            enable,
            static_cast<wifi_vendor_ie_type_t>(type),
            static_cast<wifi_vendor_ie_id_t>(id),
            enable ? vnd_ie.data() : nullptr
        ),
        "Failed to set vendor IE"
    );
}

result<void> try_set_vendor_ie_cb(vendor_ie_cb cb, void* ctx) {
    auto res = check(
        esp_wifi_set_vendor_ie_cb(cb != nullptr ? vendor_ie_trampoline : nullptr, nullptr),
        "Failed to set vendor IE callback"
    );
    if (res) {
        s_vendor_ie_cb.store(cb, ctx);
    }
    return res;
}

// =============================================================================
// CSI
// =============================================================================

result<void> try_set_csi(bool en) {
    return check(esp_wifi_set_csi(en), "Failed to set CSI");
}

result<void> try_set_csi_config(const csi_config& cfg) {
    if (!csi_config_in_range(cfg)) {
        return error(idfxx::errc::invalid_arg);
    }
    auto c = to_idf_csi_config(cfg);
    return check(esp_wifi_set_csi_config(&c), "Failed to set CSI config");
}

result<csi_config> try_get_csi_config() {
    wifi_csi_config_t c{};
    auto err = esp_wifi_get_csi_config(&c);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get CSI config: %s", esp_err_to_name(err));
        return wifi_error(err);
    }
    return from_idf_csi_config(c);
}

result<void> try_set_csi_rx_cb(csi_rx_cb cb, void* ctx) {
    auto res = check(
        esp_wifi_set_csi_rx_cb(cb != nullptr ? csi_trampoline : nullptr, nullptr),
        "Failed to set CSI RX callback"
    );
    if (res) {
        s_csi_cb.store(cb, ctx);
    }
    return res;
}

// =============================================================================
// FTM
// =============================================================================

result<void> try_ftm_initiate_session(const ftm_initiator_config& cfg) {
    wifi_ftm_initiator_cfg_t idf_cfg{};
    std::memcpy(idf_cfg.resp_mac, cfg.resp_mac.data(), 6);
    idf_cfg.channel = cfg.channel;
    idf_cfg.frm_count = cfg.frame_count;
    auto burst_units = (cfg.burst_period.count() + 99) / 100;
    if (cfg.burst_period.count() < 0 || burst_units > std::numeric_limits<uint16_t>::max()) {
        return wifi_error(ESP_ERR_INVALID_ARG);
    }
    idf_cfg.burst_period = static_cast<uint16_t>(burst_units);
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 0, 0)
    idf_cfg.use_get_report_api = cfg.use_get_report_api;
#endif
    return check(esp_wifi_ftm_initiate_session(&idf_cfg), "Failed to initiate FTM session");
}

result<void> try_ftm_end_session() {
    return check(esp_wifi_ftm_end_session(), "Failed to end FTM session");
}

result<void> try_ftm_resp_set_offset(quanta::spatial::centimeters offset) {
    if (offset.count() < std::numeric_limits<int16_t>::min() ||
        offset.count() > std::numeric_limits<int16_t>::max()) {
        return wifi_error(ESP_ERR_INVALID_ARG);
    }
    return check(
        esp_wifi_ftm_resp_set_offset(static_cast<int16_t>(offset.count())),
        "Failed to set FTM responder offset"
    );
}

// FTM timestamps are unsigned picosecond counts. An int64 holds about 106 days of picoseconds.
static idfxx::chrono::picoseconds to_picoseconds(uint64_t ps) {
    return idfxx::chrono::picoseconds{static_cast<int64_t>(ps)};
}

result<std::vector<ftm_report_entry>> try_ftm_get_report(uint8_t max_entries) {
    std::vector<wifi_ftm_report_entry_t> idf_entries(max_entries);
    auto err = esp_wifi_ftm_get_report(idf_entries.data(), max_entries);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "Failed to get FTM report: %s", esp_err_to_name(err));
        return wifi_error(err);
    }

    std::vector<ftm_report_entry> entries;
    entries.reserve(max_entries);
    for (uint8_t i = 0; i < max_entries; ++i) {
        ftm_report_entry entry;
        entry.dlog_token = idf_entries[i].dlog_token;
        entry.rssi = quanta::electro::dbm{idf_entries[i].rssi};
        entry.rtt = idfxx::chrono::picoseconds{idf_entries[i].rtt};
        entry.t1 = to_picoseconds(idf_entries[i].t1);
        entry.t2 = to_picoseconds(idf_entries[i].t2);
        entry.t3 = to_picoseconds(idf_entries[i].t3);
        entry.t4 = to_picoseconds(idf_entries[i].t4);
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)
        entry.freq_offset_ppm = idf_entries[i].ppm;
#endif
        entries.push_back(entry);
    }
    return entries;
}

// =============================================================================
// Miscellaneous
// =============================================================================

int64_t get_tsf_time(enum role iface) {
    return esp_wifi_get_tsf_time(to_wifi_if(iface));
}

result<void> try_statis_dump(flags<statis_module> modules) {
    return check(esp_wifi_statis_dump(idfxx::to_underlying(modules)), "Failed to dump statistics");
}

result<void> try_config_11b_rate(enum role iface, bool disable) {
    return check(
        esp_wifi_config_11b_rate(to_wifi_if(iface), disable), "Failed to configure 11b rate"
    );
}

result<void> try_config_80211_tx_rate(enum role iface, enum phy_rate rate) {
    return check(
        esp_wifi_config_80211_tx_rate(
            to_wifi_if(iface), static_cast<wifi_phy_rate_t>(std::to_underlying(rate))
        ),
        "Failed to configure 802.11 TX rate"
    );
}

result<void> try_disable_pmf_config(enum role iface) {
    return check(esp_wifi_disable_pmf_config(to_wifi_if(iface)), "Failed to disable PMF config");
}

result<void> try_set_dynamic_cs(bool enabled) {
    return check(esp_wifi_set_dynamic_cs(enabled), "Failed to set dynamic CS");
}

result<void> try_connectionless_module_set_wake_interval(std::chrono::milliseconds interval) {
    if (interval.count() < 0 || interval.count() > std::numeric_limits<uint16_t>::max()) {
        return wifi_error(ESP_ERR_INVALID_ARG);
    }
    return check(
        esp_wifi_connectionless_module_set_wake_interval(static_cast<uint16_t>(interval.count())),
        "Failed to set connectionless module wake interval"
    );
}

// =============================================================================
// Default netif creation helpers
// =============================================================================

#ifdef CONFIG_COMPILER_CXX_EXCEPTIONS
netif::interface make_sta_netif() {
    return unwrap(try_make_sta_netif());
}

netif::interface make_ap_netif() {
    return unwrap(try_make_ap_netif());
}
#endif

// The default Wi-Fi netifs register the Wi-Fi driver and default event handlers for the handle.
// Only esp_netif_destroy_default_wifi releases them.
static void destroy_default_wifi_netif(esp_netif_t* handle) {
    esp_netif_destroy_default_wifi(handle);
}

result<netif::interface> try_make_sta_netif() {
    auto* handle = esp_netif_create_default_wifi_sta();
    if (handle == nullptr) {
        return netif_error(ESP_ERR_ESP_NETIF_INIT_FAILED);
    }
    return netif::interface::take(handle, destroy_default_wifi_netif);
}

result<netif::interface> try_make_ap_netif() {
    auto* handle = esp_netif_create_default_wifi_ap();
    if (handle == nullptr) {
        return netif_error(ESP_ERR_ESP_NETIF_INIT_FAILED);
    }
    return netif::interface::take(handle, destroy_default_wifi_netif);
}

} // namespace idfxx::wifi

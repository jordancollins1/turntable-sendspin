#include "wifi_portal.hpp"

#include "app_config.hpp"
#include "app_state.hpp"

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "mdns.h"

#include <atomic>
#include <cstring>

static const char* TAG = "wifi_portal";
static constexpr const char* AP_SSID = "Turntable-Setup";

static esp_netif_t* s_sta_netif = nullptr;
static esp_netif_t* s_ap_netif = nullptr;
static TaskHandle_t s_dns_task = nullptr;
static bool s_mdns_started = false;
static bool s_wifi_started = false;
static std::atomic<bool> s_has_saved_wifi{false};
static std::atomic<bool> s_sta_connecting{false};
static std::atomic<int64_t> s_disconnected_since_us{0};
static std::atomic<int64_t> s_last_retry_us{0};

// Minimal captive-portal DNS server: answers every A-record query with 192.168.4.1
static void captive_dns_task(void*) {
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "Failed to open captive DNS socket");
        s_dns_task = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(53);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "Captive DNS bind failed");
        close(sock);
        s_dns_task = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    timeval tv{.tv_sec = 1, .tv_usec = 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t buf[512];
    ESP_LOGI(TAG, "Captive portal DNS server started on UDP :53");

    while (app_state().ap_mode.load()) {
        sockaddr_in client{};
        socklen_t client_len = sizeof(client);
        int len = recvfrom(sock, buf, sizeof(buf) - 16, 0,
                           reinterpret_cast<sockaddr*>(&client), &client_len);
        if (len < 12) {
            continue;
        }

        // Convert query into authoritative A-record answer pointing to 192.168.4.1
        buf[2] = 0x81;  // QR=1, AA=0, RD=1
        buf[3] = 0x80;  // RA=1, RCODE=0
        buf[6] = 0x00;
        buf[7] = 0x01;  // ANCOUNT = 1
        buf[8] = 0x00;
        buf[9] = 0x00;
        buf[10] = 0x00;
        buf[11] = 0x00;

        // Pointer to question name (0xC00C), Type A (1), Class IN (1), TTL 60, RDLEN 4, IP 192.168.4.1
        static const uint8_t answer[16] = {
            0xC0, 0x0C,
            0x00, 0x01,
            0x00, 0x01,
            0x00, 0x00, 0x00, 0x3C,
            0x00, 0x04,
            192, 168, 4, 1
        };
        memcpy(buf + len, answer, sizeof(answer));
        sendto(sock, buf, len + sizeof(answer), 0,
               reinterpret_cast<sockaddr*>(&client), client_len);
    }

    close(sock);
    s_dns_task = nullptr;
    vTaskDelete(nullptr);
}

static void start_captive_dns() {
    if (!s_dns_task) {
        xTaskCreatePinnedToCore(captive_dns_task, "captive_dns", 3072, nullptr, 3, &s_dns_task, 0);
    }
}

void wifi_portal_update_mdns(const std::string& host, const std::string& friendly_name) {
    bool first_init = !s_mdns_started;
    if (first_init) {
        if (mdns_init() != ESP_OK) {
            ESP_LOGW(TAG, "mDNS init failed");
            return;
        }
        s_mdns_started = true;
    }

    mdns_hostname_set(host.c_str());
    mdns_instance_name_set(friendly_name.c_str());

    if (!first_init) {
        mdns_service_remove("_http", "_tcp");
    }
    mdns_service_add(friendly_name.c_str(), "_http", "_tcp", 80, nullptr, 0);
    ESP_LOGI(TAG, "mDNS advertising %s.local (HTTP :80 & Lossless WAV :8080, name='%s')",
             host.c_str(), friendly_name.c_str());
}

void wifi_portal_start_ap() {
    auto& st = app_state();
    st.wifi_connected.store(false);
    st.ap_mode.store(true);

    xSemaphoreTake(st.lock, portMAX_DELAY);
    st.ap_ssid = AP_SSID;
    st.ip_addr = "192.168.4.1";
    xSemaphoreGive(st.lock);

    wifi_config_t ap_cfg{};
    strncpy(reinterpret_cast<char*>(ap_cfg.ap.ssid), AP_SSID, sizeof(ap_cfg.ap.ssid) - 1);
    ap_cfg.ap.ssid_len = static_cast<uint8_t>(strlen(AP_SSID));
    ap_cfg.ap.channel = 6;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;

    if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_mode(APSTA) failed");
    }
    if (esp_wifi_set_config(WIFI_IF_AP, &ap_cfg) != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_config(AP) failed");
    }
    if (!s_wifi_started) {
        ESP_ERROR_CHECK(esp_wifi_start());
        s_wifi_started = true;
    }

    start_captive_dns();
    ESP_LOGW(TAG, "Setup hotspot active: SSID='%s' -> http://192.168.4.1 (STA auto-reconnect still running)", AP_SSID);
}

static void wifi_reconnect_task(void*) {
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (!s_has_saved_wifi.load(std::memory_order_relaxed)) {
            continue;
        }
        auto& st = app_state();
        if (st.wifi_connected.load(std::memory_order_relaxed)) {
            continue;
        }

        const int64_t now_us = esp_timer_get_time();
        int64_t disc_us = s_disconnected_since_us.load(std::memory_order_relaxed);
        if (disc_us == 0) {
            s_disconnected_since_us.store(now_us, std::memory_order_relaxed);
            disc_us = now_us;
        }

        const int64_t offline_s = (now_us - disc_us) / 1'000'000LL;

        // If Wi-Fi has been out >2 minutes, bring up fallback setup hotspot in APSTA mode
        // while continuing to reconnect to the saved home router indefinitely!
        if (offline_s >= 120 && !st.ap_mode.load(std::memory_order_relaxed)) {
            ESP_LOGW(TAG, "Wi-Fi offline %lld s; enabling fallback APSTA setup hotspot while retrying STA",
                     static_cast<long long>(offline_s));
            wifi_portal_start_ap();
            s_sta_connecting.store(false, std::memory_order_relaxed);
        }

        if (s_sta_connecting.load(std::memory_order_relaxed)) {
            // Safety reset in case a connect attempt silently stalled >25s
            if ((now_us - s_last_retry_us.load(std::memory_order_relaxed)) < 25'000'000LL) {
                continue;
            }
            s_sta_connecting.store(false, std::memory_order_relaxed);
        }

        const int64_t retry_interval_us = st.ap_mode.load(std::memory_order_relaxed) ? 15'000'000LL : 4'000'000LL;
        if ((now_us - s_last_retry_us.load(std::memory_order_relaxed)) >= retry_interval_us) {
            s_last_retry_us.store(now_us, std::memory_order_relaxed);
            s_sta_connecting.store(true, std::memory_order_relaxed);
            ESP_LOGI(TAG, "Wi-Fi offline (%lld s); attempting STA reconnect...", static_cast<long long>(offline_s));
            esp_err_t err = esp_wifi_connect();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "esp_wifi_connect returned %s", esp_err_to_name(err));
                s_sta_connecting.store(false, std::memory_order_relaxed);
            }
        }
    }
}

static void wifi_event_handler(void*, esp_event_base_t base, int32_t id, void* data) {
    auto& st = app_state();

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
        esp_wifi_set_ps(WIFI_PS_NONE);
        if (s_has_saved_wifi.load(std::memory_order_relaxed) && !st.wifi_connected.load(std::memory_order_relaxed)) {
            s_last_retry_us.store(esp_timer_get_time(), std::memory_order_relaxed);
            s_sta_connecting.store(true, std::memory_order_relaxed);
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        // Re-assert WIFI_PS_NONE on EVERY (re-)association so WPA3 rekeys/roams NEVER re-enable 307ms modem sleep!
        esp_wifi_set_ps(WIFI_PS_NONE);
        ESP_LOGI(TAG, "Wi-Fi STA associated (power-save OFF)");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        auto* disc = static_cast<wifi_event_sta_disconnected_t*>(data);
        const bool was_connected = st.wifi_connected.exchange(false);
        s_sta_connecting.store(false, std::memory_order_relaxed);
        if (was_connected || s_disconnected_since_us.load(std::memory_order_relaxed) == 0) {
            s_disconnected_since_us.store(esp_timer_get_time(), std::memory_order_relaxed);
            ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%u); background auto-reconnect active",
                     disc ? static_cast<unsigned>(disc->reason) : 0U);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        st.wifi_connected.store(false);
        s_sta_connecting.store(false, std::memory_order_relaxed);
        s_disconnected_since_us.store(esp_timer_get_time(), std::memory_order_relaxed);
        ESP_LOGW(TAG, "Wi-Fi lost DHCP IP; forcing clean reconnect");
        esp_wifi_disconnect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        auto* evt = static_cast<ip_event_got_ip_t*>(data);
        char ip_buf[32];
        snprintf(ip_buf, sizeof(ip_buf), IPSTR, IP2STR(&evt->ip_info.ip));

        const bool was_ap = st.ap_mode.exchange(false);
        s_sta_connecting.store(false, std::memory_order_relaxed);
        s_disconnected_since_us.store(0, std::memory_order_relaxed);
        st.wifi_connected.store(true);
        xSemaphoreTake(st.lock, portMAX_DELAY);
        st.ip_addr = ip_buf;
        xSemaphoreGive(st.lock);

        // If we had spun up the fallback setup hotspot during a long outage, shut it back down cleanly!
        if (was_ap) {
            ESP_LOGI(TAG, "Home Wi-Fi recovered! Disabling fallback setup hotspot");
            esp_wifi_set_mode(WIFI_MODE_STA);
        }

        // Keep Wi-Fi fully awake on 802.11g/n for real-time audio & zero USB IRQ jitter
        esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
        esp_wifi_set_ps(WIFI_PS_NONE);

        auto cfg = app_config_get();
        wifi_portal_update_mdns(cfg.mdns_host, cfg.device_name);
        ESP_LOGI(TAG, "Wi-Fi connected! IP: %s (http://%s.local)", ip_buf, cfg.mdns_host.c_str());
    }
}

void wifi_portal_init() {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();
    (void)s_sta_netif;
    (void)s_ap_netif;

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, nullptr, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, nullptr, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_LOST_IP, &wifi_event_handler, nullptr, nullptr));

    auto cfg = app_config_get();
    if (cfg.wifi_ssid.empty()) {
        s_has_saved_wifi.store(false);
        ESP_LOGI(TAG, "No Wi-Fi SSID configured; starting setup hotspot");
        wifi_portal_start_ap();
        return;
    }

    s_has_saved_wifi.store(true);
    wifi_config_t sta_cfg{};
    strncpy(reinterpret_cast<char*>(sta_cfg.sta.ssid), cfg.wifi_ssid.c_str(), sizeof(sta_cfg.sta.ssid) - 1);
    strncpy(reinterpret_cast<char*>(sta_cfg.sta.password), cfg.wifi_pass.c_str(), sizeof(sta_cfg.sta.password) - 1);
    sta_cfg.sta.threshold.authmode = cfg.wifi_pass.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    s_wifi_started = true;
    // esp_wifi_set_protocol() MUST be called AFTER esp_wifi_start() (otherwise returns ESP_ERR_WIFI_NOT_STARTED!)
    esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
    esp_wifi_set_ps(WIFI_PS_NONE);

    // Watchdog task guarantees indefinite recovery after any Wi-Fi / router / power outage
    if (xTaskCreatePinnedToCoreWithCaps(
            wifi_reconnect_task, "wifi_reconn", 3072, nullptr, 2, nullptr, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        xTaskCreatePinnedToCore(wifi_reconnect_task, "wifi_reconn", 3072, nullptr, 2, nullptr, 0);
    }
    ESP_LOGI(TAG, "Connecting to Wi-Fi SSID '%s' (802.11g/n, power-save OFF, indefinite auto-reconnect)...",
             cfg.wifi_ssid.c_str());
}

bool wifi_portal_is_connected() {
    return app_state().wifi_connected.load();
}

bool wifi_portal_is_ap_mode() {
    return app_state().ap_mode.load();
}

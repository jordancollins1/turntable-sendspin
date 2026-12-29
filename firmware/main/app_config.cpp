#include "app_config.hpp"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

#include <algorithm>
#include <cstring>

static const char* TAG = "app_config";
static const char* NVS_NS = "tt_cfg";

static SemaphoreHandle_t s_mutex = nullptr;
static AppConfig s_cfg;

static std::string nvs_get_str_or(nvs_handle_t h, const char* key, const std::string& def) {
    size_t len = 0;
    if (nvs_get_str(h, key, nullptr, &len) != ESP_OK || len == 0) {
        return def;
    }
    std::string out(len, '\0');
    if (nvs_get_str(h, key, out.data(), &len) != ESP_OK) {
        return def;
    }
    if (!out.empty() && out.back() == '\0') {
        out.pop_back();
    }
    return out;
}

static uint32_t nvs_get_u32_or(nvs_handle_t h, const char* key, uint32_t def) {
    uint32_t val = def;
    nvs_get_u32(h, key, &val);
    return val;
}

static int32_t nvs_get_i32_or(nvs_handle_t h, const char* key, int32_t def) {
    int32_t val = def;
    nvs_get_i32(h, key, &val);
    return val;
}

static uint8_t nvs_get_u8_or(nvs_handle_t h, const char* key, uint8_t def) {
    uint8_t val = def;
    nvs_get_u8(h, key, &val);
    return val;
}

void app_config_init() {
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing NVS partition (%s)", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "No saved config yet; using defaults");
        return;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_cfg.wifi_ssid = nvs_get_str_or(h, "wifi_ssid", "");
    s_cfg.wifi_pass = nvs_get_str_or(h, "wifi_pass", "");
    s_cfg.device_name = nvs_get_str_or(h, "dev_name", "Turntable");
    s_cfg.mdns_host = nvs_get_str_or(h, "mdns_host", "turntable");
    s_cfg.codec = nvs_get_str_or(h, "codec", "flac");
    s_cfg.sendspin_port = static_cast<uint16_t>(nvs_get_u32_or(h, "ss_port", 8928));
    s_cfg.sendspin_server_url = nvs_get_str_or(h, "ss_url", "");

    s_cfg.threshold_dbfs = static_cast<float>(nvs_get_i32_or(h, "thresh_x10", -450)) / 10.0f;
    s_cfg.present_hold_ms = nvs_get_u32_or(h, "pres_ms", 600);
    s_cfg.absent_hold_ms = nvs_get_u32_or(h, "abs_ms", 15000);
    s_cfg.usb_swap_dp_dm = nvs_get_u8_or(h, "usb_swap", 0) != 0;

    s_cfg.shazam_url = nvs_get_str_or(h, "shaz_url", "");
    s_cfg.auto_recognize = nvs_get_u8_or(h, "auto_rec", 1) != 0;
    s_cfg.recognize_interval_s = std::clamp<uint32_t>(nvs_get_u32_or(h, "rec_int", 40), 15, 300);

    s_cfg.ha_url = nvs_get_str_or(h, "ha_url", "");
    s_cfg.ha_token = nvs_get_str_or(h, "ha_tok", "");
    s_cfg.ha_webhook_id = nvs_get_str_or(h, "ha_wh", "");
    s_cfg.ha_script_entity = nvs_get_str_or(h, "ha_scr", "");

    s_cfg.brightness = std::clamp<uint8_t>(nvs_get_u8_or(h, "bright", 85), 5, 100);
    s_cfg.flip_display = nvs_get_u8_or(h, "flip", 0) != 0;
    s_cfg.invert_colors = nvs_get_u8_or(h, "invert", 1) != 0;
    s_cfg.sleep_when_idle = nvs_get_u8_or(h, "scr_sleep", 1) != 0;
    s_cfg.gap_x = static_cast<int16_t>(std::clamp<int32_t>(nvs_get_i32_or(h, "gap_x", 0), 0, 120));
    s_cfg.gap_y = static_cast<int16_t>(std::clamp<int32_t>(nvs_get_i32_or(h, "gap_y", 35), 0, 120));
    xSemaphoreGive(s_mutex);

    nvs_close(h);
    ESP_LOGI(TAG, "Loaded config: name='%s', wifi='%s', codec='%s'",
             s_cfg.device_name.c_str(),
             s_cfg.wifi_ssid.empty() ? "(unset)" : s_cfg.wifi_ssid.c_str(),
             s_cfg.codec.c_str());
}

AppConfig app_config_get() {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    AppConfig copy = s_cfg;
    xSemaphoreGive(s_mutex);
    return copy;
}

bool app_config_save(const AppConfig& in) {
    AppConfig cfg = in;
    if (cfg.device_name.empty()) cfg.device_name = "Turntable";
    if (cfg.mdns_host.empty()) cfg.mdns_host = "turntable";
    if (cfg.codec != "pcm" && cfg.codec != "flac" && cfg.codec != "opus") cfg.codec = "flac";
    if (cfg.sendspin_port == 0) cfg.sendspin_port = 8928;
    cfg.threshold_dbfs = std::clamp(cfg.threshold_dbfs, -90.0f, -5.0f);
    cfg.present_hold_ms = std::clamp<uint32_t>(cfg.present_hold_ms, 50, 10000);
    cfg.absent_hold_ms = std::clamp<uint32_t>(cfg.absent_hold_ms, 1000, 120000);
    cfg.recognize_interval_s = std::clamp<uint32_t>(cfg.recognize_interval_s, 15, 300);
    cfg.brightness = std::clamp<uint8_t>(cfg.brightness, 5, 100);
    cfg.gap_x = static_cast<int16_t>(std::clamp<int>(cfg.gap_x, 0, 120));
    cfg.gap_y = static_cast<int16_t>(std::clamp<int>(cfg.gap_y, 0, 120));

    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS for writing");
        return false;
    }

    nvs_set_str(h, "wifi_ssid", cfg.wifi_ssid.c_str());
    nvs_set_str(h, "wifi_pass", cfg.wifi_pass.c_str());
    nvs_set_str(h, "dev_name", cfg.device_name.c_str());
    nvs_set_str(h, "mdns_host", cfg.mdns_host.c_str());
    nvs_set_str(h, "codec", cfg.codec.c_str());
    nvs_set_u32(h, "ss_port", cfg.sendspin_port);
    nvs_set_str(h, "ss_url", cfg.sendspin_server_url.c_str());

    nvs_set_i32(h, "thresh_x10", static_cast<int32_t>(cfg.threshold_dbfs * 10.0f));
    nvs_set_u32(h, "pres_ms", cfg.present_hold_ms);
    nvs_set_u32(h, "abs_ms", cfg.absent_hold_ms);
    nvs_set_u8(h, "usb_swap", cfg.usb_swap_dp_dm ? 1 : 0);

    nvs_set_str(h, "shaz_url", cfg.shazam_url.c_str());
    nvs_set_u8(h, "auto_rec", cfg.auto_recognize ? 1 : 0);
    nvs_set_u32(h, "rec_int", cfg.recognize_interval_s);

    nvs_set_str(h, "ha_url", cfg.ha_url.c_str());
    nvs_set_str(h, "ha_tok", cfg.ha_token.c_str());
    nvs_set_str(h, "ha_wh", cfg.ha_webhook_id.c_str());
    nvs_set_str(h, "ha_scr", cfg.ha_script_entity.c_str());

    nvs_set_u8(h, "bright", cfg.brightness);
    nvs_set_u8(h, "flip", cfg.flip_display ? 1 : 0);
    nvs_set_u8(h, "invert", cfg.invert_colors ? 1 : 0);
    nvs_set_u8(h, "scr_sleep", cfg.sleep_when_idle ? 1 : 0);
    nvs_set_i32(h, "gap_x", cfg.gap_x);
    nvs_set_i32(h, "gap_y", cfg.gap_y);

    esp_err_t err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS commit failed: %s", esp_err_to_name(err));
        return false;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_cfg = cfg;
    xSemaphoreGive(s_mutex);
    return true;
}

void app_config_factory_reset() {
    nvs_handle_t h = 0;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    if (nvs_open("sendspin", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
}

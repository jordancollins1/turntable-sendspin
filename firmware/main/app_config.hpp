#pragma once

#include <cstdint>
#include <string>

struct AppConfig {
    // Wi-Fi
    std::string wifi_ssid;
    std::string wifi_pass;

    // Device & Sendspin
    std::string device_name = "Turntable";
    std::string mdns_host = "turntable";
    std::string codec = "flac";          // "pcm", "flac", or "opus"
    uint16_t sendspin_port = 8928;
    std::string sendspin_server_url;     // Optional manual ws://HA_IP:8928/sendspin; empty = mDNS discovery

    // Audio detection (needle drop / silence) & USB Host PHY
    float threshold_dbfs = -35.0f;       // Signal present threshold in dBFS (above ART preamp -46 dBFS noise floor)
    uint32_t present_hold_ms = 1500;     // Audio must stay above threshold this long to trigger
    uint32_t absent_hold_ms = 8000;      // Silence duration before marking idle (snappy screen clear, still rides track gaps)
    bool usb_swap_dp_dm = false;         // Optional hardware USB_WRAP D+/D- swap (OFF = native GPIO19=D-, GPIO20=D+)

    // Unraid Shazam companion (optional — audio NEVER goes through Unraid)
    std::string shazam_url;              // e.g. "http://192.168.1.50:8383"
    bool auto_recognize = true;
    uint32_t recognize_interval_s = 40;  // Re-check interval while spinning

    // Optional direct Home Assistant auto-play trigger (in addition to Sendspin line_sense)
    std::string ha_url;                  // e.g. "http://192.168.1.10:8123"
    std::string ha_token;                // Long-lived access token
    std::string ha_webhook_id;           // Optional webhook ID, or leave empty to skip
    std::string ha_script_entity;        // Optional e.g. "script.play_turntable_group"

    // 1.9" ST7789 Display
    uint8_t brightness = 85;             // 5..100 %
    bool flip_display = false;           // Rotate 180 deg in landscape
    bool invert_colors = true;           // IPS ST7789 panels usually need color inversion
    bool sleep_when_idle = true;         // Turn screen & backlight completely OFF unless audio is playing
    int16_t gap_x = 0;                   // Panel X pixel offset (landscape 320px axis)
    int16_t gap_y = 35;                  // Panel Y pixel offset (170px active inside 240px GRAM)
};

void app_config_init();
AppConfig app_config_get();
bool app_config_save(const AppConfig& cfg);
void app_config_factory_reset();

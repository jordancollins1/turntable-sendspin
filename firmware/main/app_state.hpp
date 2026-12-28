#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

constexpr int ART_WIDTH = 160;
constexpr int ART_HEIGHT = 160;
constexpr size_t ART_RGB565_BYTES = ART_WIDTH * ART_HEIGHT * 2;

struct TrackInfo {
    std::string title;
    std::string artist;
    std::string album;
    std::string source;        // "Shazam", "Manual", etc.
    uint32_t art_version = 0;  // Increments whenever art buffer updates
    bool has_art = false;
};

struct AppRuntimeState {
    SemaphoreHandle_t lock = nullptr;

    // Network
    std::atomic<bool> wifi_connected{false};
    std::atomic<bool> ap_mode{false};
    std::string ip_addr;
    std::string ap_ssid;

    // USB Preamp
    std::atomic<bool> usb_connected{false};
    std::string usb_product;
    uint32_t sample_rate = 48000;
    uint8_t channels = 2;
    std::atomic<float> rms_dbfs{-96.0f};
    std::atomic<float> peak_dbfs{-96.0f};
    std::atomic<bool> signal_present{false};
    std::atomic<uint32_t> usb_frames_rx{0};

    // Sendspin
    std::atomic<bool> sendspin_started{false};
    std::atomic<bool> sendspin_connected{false};
    std::atomic<bool> sendspin_paired{false};
    std::atomic<bool> sendspin_streaming{false};
    std::atomic<uint32_t> dropped_writes{0};
    std::string sendspin_client_id;
    std::string sendspin_pairing_token;
    std::string pairing_code;            // Non-empty when MA shows 6-digit PIN
    bool pairing_window_prompt = false;  // True when user gesture needed to admit pairing

    // Direct HTTP MP3 Cast stream (:8080/stream.mp3)
    std::atomic<int> mp3_listeners{0};

    // Track / Shazam
    std::atomic<bool> recognizing{false};
    std::string last_shazam_status;
    TrackInfo track;
    uint16_t* art_rgb565 = nullptr;      // PSRAM 160x160 RGB565 (byte-swapped for SPI ST7789)
};

inline AppRuntimeState& app_state() {
    static AppRuntimeState state;
    return state;
}

inline void app_state_init() {
    auto& s = app_state();
    if (!s.lock) {
        s.lock = xSemaphoreCreateMutex();
    }
    if (!s.art_rgb565) {
        s.art_rgb565 = static_cast<uint16_t*>(
            heap_caps_calloc(ART_WIDTH * ART_HEIGHT, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!s.art_rgb565) {
            s.art_rgb565 = static_cast<uint16_t*>(calloc(ART_WIDTH * ART_HEIGHT, sizeof(uint16_t)));
        }
    }
}

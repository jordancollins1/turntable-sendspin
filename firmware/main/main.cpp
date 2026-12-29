#include "app_config.hpp"
#include "app_state.hpp"
#include "display_st7789.hpp"
#include "log_buffer.hpp"
#include "mp3_stream.hpp"
#include "sendspin_service.hpp"
#include "shazam_client.hpp"
#include "usb_audio.hpp"
#include "web_ui.hpp"
#include "wifi_portal.hpp"

#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"

static const char* TAG = "turntable_main";
static constexpr gpio_num_t PIN_BOOT_BTN = GPIO_NUM_0;

// Built-in BOOT button:
//   Short press (<1s): approve Sendspin pairing window (or trigger Shazam if already paired & spinning)
//   Hold 3+ seconds:   enter Wi-Fi setup hotspot ("Turntable-Setup")
static void button_task(void*) {
    gpio_config_t io{};
    io.pin_bit_mask = (1ULL << PIN_BOOT_BTN);
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    gpio_config(&io);

    bool pressed = false;
    bool long_fired = false;
    int64_t press_start_us = 0;

    while (true) {
        bool down = (gpio_get_level(PIN_BOOT_BTN) == 0);
        int64_t now = esp_timer_get_time();

        if (down && !pressed) {
            pressed = true;
            long_fired = false;
            press_start_us = now;
        } else if (down && pressed && !long_fired && (now - press_start_us) >= 3'000'000LL) {
            long_fired = true;
            ESP_LOGW(TAG, "BOOT button held 3s -> launching Wi-Fi setup hotspot");
            wifi_portal_start_ap();
        } else if (!down && pressed) {
            if (!long_fired && (now - press_start_us) >= 50'000LL) {
                auto& st = app_state();
                if (!st.sendspin_paired.load() || st.pairing_window_prompt) {
                    ESP_LOGI(TAG, "BOOT short press -> confirming Sendspin pairing window");
                    sendspin_service_confirm_pairing_window();
                } else {
                    ESP_LOGI(TAG, "BOOT short press -> triggering Shazam recognition");
                    shazam_client_trigger_now();
                }
            }
            pressed = false;
        }
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}

extern "C" void app_main(void) {
    log_buffer_init();
    ESP_LOGI(TAG, "=== ESP32-S3 Turntable Sendspin Controller booting ===");

    app_state_init();
    app_config_init();

    // 1. Start USB Host FIRST on Core 1 before SPI DMA & Wi-Fi spin up
    usb_audio_init();
    vTaskDelay(pdMS_TO_TICKS(250));

    // 2. Bring up the 1.9" ST7789 display immediately so status / AP / PIN shows right away
    display_st7789_init();

    // 3. Wi-Fi STA (or captive portal SoftAP "Turntable-Setup" if unconfigured)
    wifi_portal_init();

    // 4. Port 80 Web UI + Captive Portal + OTA uploader
    web_ui_init();

    // 5. Direct Lossless HTTP WAV Cast stream on :8080/stream.wav (zero encoder CPU!)
    //    Sendspin is intentionally disabled to free +30 KB internal DRAM & stop MA from hijacking speakers.
    mp3_stream_init();

    // 6. Optional Unraid Shazam clip client + album art fetcher + HA trigger
    shazam_client_init();

    // 7. Physical BOOT button handler
    xTaskCreatePinnedToCoreWithCaps(
        button_task, "boot_btn", 3072, nullptr, 2, nullptr, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    // Confirm OTA image healthy once all subsystems (Display, Wi-Fi, Web UI, Sendspin, USB) initialized cleanly
    esp_ota_mark_app_valid_cancel_rollback();

    ESP_LOGI(TAG, "All subsystems initialized (free internal DRAM: %u KB, PSRAM: %u KB)",
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}

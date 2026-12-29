#include "display_st7789.hpp"

#include "app_config.hpp"
#include "app_state.hpp"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "lvgl.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>

static const char* TAG = "display";

// Safe ESP32-S3 N16R8 SPI2 pins (avoids GPIO 19/20 USB and GPIO 35-37 Octal PSRAM)
static constexpr gpio_num_t PIN_SCLK = GPIO_NUM_12;
static constexpr gpio_num_t PIN_MOSI = GPIO_NUM_11;
static constexpr gpio_num_t PIN_CS   = GPIO_NUM_10;
static constexpr gpio_num_t PIN_DC   = GPIO_NUM_13;
static constexpr gpio_num_t PIN_RST  = GPIO_NUM_14;
static constexpr gpio_num_t PIN_BL   = GPIO_NUM_9;

// 1.9" ST7789V2 panel in landscape (320 x 170)
static constexpr int LCD_W = 320;
static constexpr int LCD_H = 170;
static constexpr int LV_BUF_LINES = 12; // Single 7.6 KB DMA strip frees +18 KB internal DRAM for Wi-Fi/LWIP!
static constexpr int ART_CARD_SZ = 144; // Fits cleanly with 13px top/bottom breathing room!
static constexpr int EQ_BARS = 10;

static esp_lcd_panel_handle_t s_panel = nullptr;
static SemaphoreHandle_t s_lv_mutex = nullptr;
static SemaphoreHandle_t s_dma_done_sem = nullptr;
static lv_display_t* s_disp = nullptr;

// Auto-sleep backlight & panel power state
static std::atomic<uint8_t> s_target_brightness{85};
static std::atomic<bool> s_sleep_when_idle{true};
static std::atomic<bool> s_panel_asleep{false};
static std::atomic<int64_t> s_wake_until_us{0};
static uint8_t s_current_bl_duty = 0;

static void set_backlight_duty_raw(uint8_t duty) {
    s_current_bl_duty = duty;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static void fade_backlight_to(uint8_t target_duty, int steps = 12, int step_ms = 20) {
    const int start = s_current_bl_duty;
    if (start == target_duty) return;
    for (int i = 1; i <= steps; ++i) {
        int d = start + ((static_cast<int>(target_duty) - start) * i) / steps;
        set_backlight_duty_raw(static_cast<uint8_t>(std::clamp(d, 0, 255)));
        vTaskDelay(pdMS_TO_TICKS(step_ms));
    }
}

// Material You UI widgets
static lv_obj_t* s_scr = nullptr;
static lv_obj_t* s_art_card = nullptr;
static lv_obj_t* s_art_img = nullptr;
static lv_obj_t* s_vinyl_wrap = nullptr;
static lv_obj_t* s_vinyl_label = nullptr;
static lv_obj_t* s_vinyl_dot = nullptr;

static lv_obj_t* s_pill = nullptr;
static lv_obj_t* s_pill_dot = nullptr;
static lv_obj_t* s_pill_lbl = nullptr;
static lv_obj_t* s_wifi_dot = nullptr;

static lv_obj_t* s_title_lbl = nullptr;
static lv_obj_t* s_artist_lbl = nullptr;
static lv_obj_t* s_album_lbl = nullptr;

static lv_obj_t* s_eq_bars[EQ_BARS] = {};
static lv_obj_t* s_sub_wifi_pill = nullptr;
static lv_obj_t* s_sub_wifi_lbl = nullptr;

// Pairing overlay modal (only visible during active Sendspin pairing)
static lv_obj_t* s_pair_overlay = nullptr;
static lv_obj_t* s_pair_sub = nullptr;
static lv_obj_t* s_pair_pin = nullptr;

// Resized 144x144 RGB565 album art buffer for LVGL image widget
static uint16_t* s_art_disp_buf = nullptr;
static lv_image_dsc_t s_art_dsc{};

struct TonalPalette {
    lv_color_t bg_top;
    lv_color_t bg_bot;
    lv_color_t accent;
    lv_color_t pill_bg;
};

static TonalPalette default_palette() {
    return {
        lv_color_hex(0x131316),  // Material You dark neutral surface
        lv_color_hex(0x1F1B24),  // Soft dark tonal tint
        lv_color_hex(0xA8C7FA),  // Google Material You Blue 80
        lv_color_hex(0x283244),  // Tonal pill surface
    };
}

// Extracts a vibrant Material You accent & dark tonal background from the decoded album art
static TonalPalette extract_material_you_palette(const uint16_t* rgb565, int w, int h) {
    uint64_t r_sum = 0, g_sum = 0, b_sum = 0, count = 0;
    for (int y = 0; y < h; y += 4) {
        for (int x = 0; x < w; x += 4) {
            uint16_t p = rgb565[y * w + x];
            uint8_t r = ((p >> 11) & 0x1F) * 255 / 31;
            uint8_t g = ((p >> 5) & 0x3F) * 255 / 63;
            uint8_t b = (p & 0x1F) * 255 / 31;
            int mx = std::max({r, g, b});
            int mn = std::min({r, g, b});
            // Favor saturated mid-bright pixels (skip pure black/white backgrounds)
            if (mx > 45 && mn < 220 && (mx - mn) > 25) {
                r_sum += r;
                g_sum += g;
                b_sum += b;
                count++;
            }
        }
    }
    if (count < 16) {
        return {
            lv_color_hex(0x141316),
            lv_color_hex(0x241E19),
            lv_color_hex(0xF6C86E),
            lv_color_hex(0x332A1D),
        };
    }

    float r = static_cast<float>(r_sum) / static_cast<float>(count);
    float g = static_cast<float>(g_sum) / static_cast<float>(count);
    float b = static_cast<float>(b_sum) / static_cast<float>(count);

    // Lift toward pastel Material You Primary-80 tone for dark-mode legibility
    auto clamp8 = [](float v) -> uint8_t {
        return static_cast<uint8_t>(std::clamp(v, 0.0f, 255.0f));
    };
    float pr = r * 0.55f + 255.0f * 0.45f;
    float pg = g * 0.55f + 255.0f * 0.45f;
    float pb = b * 0.55f + 255.0f * 0.45f;

    // Subtle dark tonal surface tints (Google Material You Surface Container)
    uint8_t br1 = clamp8(16.0f + r * 0.07f);
    uint8_t bg1 = clamp8(16.0f + g * 0.07f);
    uint8_t bb1 = clamp8(18.0f + b * 0.07f);

    uint8_t br2 = clamp8(20.0f + r * 0.17f);
    uint8_t bg2 = clamp8(20.0f + g * 0.17f);
    uint8_t bb2 = clamp8(22.0f + b * 0.17f);

    uint8_t tr = clamp8(28.0f + r * 0.22f);
    uint8_t tg = clamp8(28.0f + g * 0.22f);
    uint8_t tb = clamp8(30.0f + b * 0.22f);

    return {
        lv_color_make(br1, bg1, bb1),
        lv_color_make(br2, bg2, bb2),
        lv_color_make(clamp8(pr), clamp8(pg), clamp8(pb)),
        lv_color_make(tr, tg, tb),
    };
}

static void apply_palette(const TonalPalette& pal) {
    lv_obj_set_style_bg_color(s_scr, pal.bg_top, 0);
    lv_obj_set_style_bg_grad_color(s_scr, pal.bg_bot, 0);
    lv_obj_set_style_text_color(s_artist_lbl, pal.accent, 0);
    lv_obj_set_style_bg_color(s_vinyl_label, pal.accent, 0);
    for (int i = 0; i < EQ_BARS; ++i) {
        lv_obj_set_style_bg_color(s_eq_bars[i], pal.accent, 0);
    }
}

static void lvgl_tick_cb(void*) {
    lv_tick_inc(2);
}

static bool IRAM_ATTR lcd_trans_done_cb(esp_lcd_panel_io_handle_t, esp_lcd_panel_io_event_data_t*, void*) {
    BaseType_t woken = pdFALSE;
    if (s_dma_done_sem) {
        xSemaphoreGiveFromISR(s_dma_done_sem, &woken);
    }
    return woken == pdTRUE;
}

static void lv_disp_flush_cb(lv_display_t* disp, const lv_area_t* area, uint8_t* px_map) {
    if (s_panel) {
        uint32_t w = static_cast<uint32_t>(area->x2 - area->x1 + 1);
        uint32_t h = static_cast<uint32_t>(area->y2 - area->y1 + 1);
        // SPI ST7789 expects big-endian RGB565; swap in-place on the internal DMA tile buffer
        lv_draw_sw_rgb565_swap(px_map, w * h);
        // Drain any stale semaphore token before kicking off DMA
        xSemaphoreTake(s_dma_done_sem, 0);
        esp_err_t err = esp_lcd_panel_draw_bitmap(
            s_panel, area->x1, area->y1, area->x2 + 1, area->y2 + 1, px_map);
        if (err == ESP_OK) {
            // Wait until SPI DMA finishes reading px_map so LVGL never overwrites an active transfer!
            xSemaphoreTake(s_dma_done_sem, pdMS_TO_TICKS(250));
        }
    }
    lv_display_flush_ready(disp);
}

static void build_material_you_ui() {
    TonalPalette pal = default_palette();

    s_scr = lv_screen_active();
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_scr, pal.bg_top, 0);
    lv_obj_set_style_bg_grad_color(s_scr, pal.bg_bot, 0);
    lv_obj_set_style_bg_grad_dir(s_scr, LV_GRAD_DIR_HOR, 0);
    lv_obj_clear_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

    // -------------------------------------------------------------------------
    // Left: Rounded Album Art Card (144x144 at x=10, y=13 — generous 13px margin)
    // -------------------------------------------------------------------------
    s_art_card = lv_obj_create(s_scr);
    lv_obj_set_size(s_art_card, ART_CARD_SZ, ART_CARD_SZ);
    lv_obj_set_pos(s_art_card, 10, 13);
    lv_obj_set_style_radius(s_art_card, 18, 0);
    lv_obj_set_style_pad_all(s_art_card, 0, 0);
    lv_obj_set_style_bg_color(s_art_card, lv_color_hex(0x1C1B20), 0);
    lv_obj_set_style_border_width(s_art_card, 1, 0);
    lv_obj_set_style_border_color(s_art_card, lv_color_hex(0x36343D), 0);
    lv_obj_set_style_clip_corner(s_art_card, true, 0);
    lv_obj_clear_flag(s_art_card, LV_OBJ_FLAG_SCROLLABLE);

    // Idle Matte Vinyl Disc inside card (hidden automatically once album art arrives)
    s_vinyl_wrap = lv_obj_create(s_art_card);
    lv_obj_set_size(s_vinyl_wrap, 118, 118);
    lv_obj_center(s_vinyl_wrap);
    lv_obj_set_style_radius(s_vinyl_wrap, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_vinyl_wrap, lv_color_hex(0x111114), 0);
    lv_obj_set_style_border_width(s_vinyl_wrap, 2, 0);
    lv_obj_set_style_border_color(s_vinyl_wrap, lv_color_hex(0x2C2B33), 0);
    lv_obj_set_style_pad_all(s_vinyl_wrap, 0, 0);
    lv_obj_clear_flag(s_vinyl_wrap, LV_OBJ_FLAG_SCROLLABLE);

    // Subtle groove ring
    lv_obj_t* groove = lv_obj_create(s_vinyl_wrap);
    lv_obj_set_size(groove, 84, 84);
    lv_obj_center(groove);
    lv_obj_set_style_radius(groove, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(groove, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(groove, 1, 0);
    lv_obj_set_style_border_color(groove, lv_color_hex(0x28272F), 0);

    // Material You colored center label
    s_vinyl_label = lv_obj_create(s_vinyl_wrap);
    lv_obj_set_size(s_vinyl_label, 42, 42);
    lv_obj_center(s_vinyl_label);
    lv_obj_set_style_radius(s_vinyl_label, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_vinyl_label, pal.accent, 0);
    lv_obj_set_style_border_width(s_vinyl_label, 0, 0);

    // Spindle hole
    lv_obj_t* spindle = lv_obj_create(s_vinyl_label);
    lv_obj_set_size(spindle, 10, 10);
    lv_obj_center(spindle);
    lv_obj_set_style_radius(spindle, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(spindle, lv_color_hex(0x131316), 0);
    lv_obj_set_style_border_width(spindle, 0, 0);

    // Orbiting highlight dot on vinyl when spinning
    s_vinyl_dot = lv_obj_create(s_vinyl_wrap);
    lv_obj_set_size(s_vinyl_dot, 7, 7);
    lv_obj_set_style_radius(s_vinyl_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_vinyl_dot, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(s_vinyl_dot, LV_OPA_70, 0);
    lv_obj_set_style_border_width(s_vinyl_dot, 0, 0);
    lv_obj_add_flag(s_vinyl_dot, LV_OBJ_FLAG_HIDDEN);

    // Album art image widget (hidden until art arrives)
    s_art_img = lv_image_create(s_art_card);
    lv_obj_center(s_art_img);
    lv_obj_add_flag(s_art_img, LV_OBJ_FLAG_HIDDEN);

    // -------------------------------------------------------------------------
    // Right Column (x = 166..310, width = 144px — safe 10px right margin)
    // -------------------------------------------------------------------------
    const int RX = 166;
    const int RW = 144;

    // Top Material You status pill
    s_pill = lv_obj_create(s_scr);
    lv_obj_set_pos(s_pill, RX, 14);
    lv_obj_set_height(s_pill, 22);
    lv_obj_set_width(s_pill, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(s_pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_pill, pal.pill_bg, 0);
    lv_obj_set_style_border_width(s_pill, 0, 0);
    lv_obj_set_style_pad_hor(s_pill, 9, 0);
    lv_obj_set_style_pad_ver(s_pill, 0, 0);
    lv_obj_set_flex_flow(s_pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_pill, 6, 0);
    lv_obj_clear_flag(s_pill, LV_OBJ_FLAG_SCROLLABLE);

    s_pill_dot = lv_obj_create(s_pill);
    lv_obj_set_size(s_pill_dot, 7, 7);
    lv_obj_set_style_radius(s_pill_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_pill_dot, lv_color_hex(0x8AB4F8), 0);
    lv_obj_set_style_border_width(s_pill_dot, 0, 0);

    s_pill_lbl = lv_label_create(s_pill);
    lv_label_set_text(s_pill_lbl, "VINYL");
    lv_obj_set_style_text_font(s_pill_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_pill_lbl, lv_color_hex(0xE8EAED), 0);

    // Subtle secondary Wi-Fi indicator dot (top-right corner, 7px)
    s_wifi_dot = lv_obj_create(s_scr);
    lv_obj_set_size(s_wifi_dot, 7, 7);
    lv_obj_set_pos(s_wifi_dot, LCD_W - 18, 21);
    lv_obj_set_style_radius(s_wifi_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_wifi_dot, lv_color_hex(0xF6C86E), 0);
    lv_obj_set_style_border_width(s_wifi_dot, 0, 0);

    // Song Title (Hero Montserrat 20 with smooth marquee scroll)
    s_title_lbl = lv_label_create(s_scr);
    lv_obj_set_pos(s_title_lbl, RX, 46);
    lv_obj_set_width(s_title_lbl, RW);
    lv_label_set_long_mode(s_title_lbl, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(s_title_lbl, "Drop the Needle");
    lv_obj_set_style_text_font(s_title_lbl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_title_lbl, lv_color_hex(0xF8F9FA), 0);

    // Artist Name (Montserrat 14 in Material You accent)
    s_artist_lbl = lv_label_create(s_scr);
    lv_obj_set_pos(s_artist_lbl, RX, 74);
    lv_obj_set_width(s_artist_lbl, RW);
    lv_label_set_long_mode(s_artist_lbl, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(s_artist_lbl, "Turntable Ready");
    lv_obj_set_style_text_font(s_artist_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_artist_lbl, pal.accent, 0);

    // Album Name (Montserrat 12 muted)
    s_album_lbl = lv_label_create(s_scr);
    lv_obj_set_pos(s_album_lbl, RX, 96);
    lv_obj_set_width(s_album_lbl, RW);
    lv_label_set_long_mode(s_album_lbl, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(s_album_lbl, "");
    lv_obj_set_style_text_font(s_album_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_album_lbl, lv_color_hex(0x9AA0A6), 0);

    // Live Google-style 10-bar rounded audio visualizer (bottom right, y=122..154)
    for (int i = 0; i < EQ_BARS; ++i) {
        lv_obj_t* bar = lv_obj_create(s_scr);
        lv_obj_set_size(bar, 9, 4);
        lv_obj_set_pos(bar, RX + i * 14, 150);
        lv_obj_set_style_radius(bar, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(bar, pal.accent, 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_80, 0);
        lv_obj_set_style_border_width(bar, 0, 0);
        s_eq_bars[i] = bar;
    }

    // Secondary unobtrusive Wi-Fi setup chip (ONLY shown when AP setup mode is active!)
    s_sub_wifi_pill = lv_obj_create(s_scr);
    lv_obj_set_pos(s_sub_wifi_pill, RX, 134);
    lv_obj_set_size(s_sub_wifi_pill, RW, 22);
    lv_obj_set_style_radius(s_sub_wifi_pill, 11, 0);
    lv_obj_set_style_bg_color(s_sub_wifi_pill, lv_color_hex(0x2B271F), 0);
    lv_obj_set_style_border_width(s_sub_wifi_pill, 1, 0);
    lv_obj_set_style_border_color(s_sub_wifi_pill, lv_color_hex(0x614D2A), 0);
    lv_obj_set_style_pad_all(s_sub_wifi_pill, 0, 0);
    lv_obj_clear_flag(s_sub_wifi_pill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_sub_wifi_pill, LV_OBJ_FLAG_HIDDEN);

    s_sub_wifi_lbl = lv_label_create(s_sub_wifi_pill);
    lv_obj_center(s_sub_wifi_lbl);
    lv_label_set_text(s_sub_wifi_lbl, "WiFi: Turntable-Setup");
    lv_obj_set_style_text_font(s_sub_wifi_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_sub_wifi_lbl, lv_color_hex(0xF6C86E), 0);

    // -------------------------------------------------------------------------
    // Sendspin Pairing Modal Overlay (only shown while actively pairing with MA)
    // -------------------------------------------------------------------------
    s_pair_overlay = lv_obj_create(s_scr);
    lv_obj_set_size(s_pair_overlay, LCD_W - 24, LCD_H - 24);
    lv_obj_center(s_pair_overlay);
    lv_obj_set_style_radius(s_pair_overlay, 20, 0);
    lv_obj_set_style_bg_color(s_pair_overlay, lv_color_hex(0x1B1F27), 0);
    lv_obj_set_style_bg_opa(s_pair_overlay, LV_OPA_90, 0);
    lv_obj_set_style_border_width(s_pair_overlay, 2, 0);
    lv_obj_set_style_border_color(s_pair_overlay, lv_color_hex(0xA8C7FA), 0);
    lv_obj_clear_flag(s_pair_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_pair_overlay, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* pair_hdr = lv_label_create(s_pair_overlay);
    lv_label_set_text(pair_hdr, "PAIR WITH MUSIC ASSISTANT");
    lv_obj_set_style_text_font(pair_hdr, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(pair_hdr, lv_color_hex(0xA8C7FA), 0);
    lv_obj_align(pair_hdr, LV_ALIGN_TOP_MID, 0, 8);

    s_pair_pin = lv_label_create(s_pair_overlay);
    lv_label_set_text(s_pair_pin, "------");
    lv_obj_set_style_text_font(s_pair_pin, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(s_pair_pin, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(s_pair_pin, LV_ALIGN_CENTER, 0, 0);

    s_pair_sub = lv_label_create(s_pair_overlay);
    lv_label_set_text(s_pair_sub, "Enter PIN in Sendspin Source");
    lv_obj_set_style_text_font(s_pair_sub, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_pair_sub, lv_color_hex(0x9AA0A6), 0);
    lv_obj_align(s_pair_sub, LV_ALIGN_BOTTOM_MID, 0, -6);
}

static void resize_art_to_card(const uint16_t* src_160, uint16_t* dst_144) {
    for (int y = 0; y < ART_CARD_SZ; ++y) {
        int sy = (y * ART_HEIGHT) / ART_CARD_SZ;
        for (int x = 0; x < ART_CARD_SZ; ++x) {
            int sx = (x * ART_WIDTH) / ART_CARD_SZ;
            dst_144[y * ART_CARD_SZ + x] = src_160[sy * ART_WIDTH + sx];
        }
    }
}

static void lvgl_ui_task(void*) {
    uint32_t last_art_ver = 0;
    std::string last_title, last_artist, last_album, last_pill_txt, last_pin;
    bool last_pair_vis = false;
    float spin = 0.0f;
    float smooth_level = 0.0f;
    int ui_tick = 0;
    int64_t last_in_use_us = 0;
    bool is_awake = true;
    static constexpr int64_t IDLE_SLEEP_DELAY_US = 15'000'000LL; // 15s after audio stops -> fade completely off

    while (true) {
        auto& st = app_state();
        const int64_t now_us = esp_timer_get_time();
        const bool ap_mode = st.ap_mode.load(std::memory_order_relaxed);
        const bool wifi_ok = st.wifi_connected.load(std::memory_order_relaxed);
        const bool usb_ok = st.usb_connected.load(std::memory_order_relaxed);
        const bool sig = st.signal_present.load(std::memory_order_relaxed);
        const bool ss_conn = st.sendspin_connected.load(std::memory_order_relaxed);
        const bool ss_stream = st.sendspin_streaming.load(std::memory_order_relaxed) ||
                               (st.mp3_listeners.load(std::memory_order_relaxed) > 0);
        const bool recognizing = st.recognizing.load(std::memory_order_relaxed);
        const float rms_db = st.rms_dbfs.load(std::memory_order_relaxed);

        const bool in_use = sig || ss_stream || ap_mode;
        if (in_use) {
            last_in_use_us = now_us;
        }
        const bool want_awake = !s_sleep_when_idle.load(std::memory_order_relaxed) ||
                                in_use ||
                                (now_us < s_wake_until_us.load(std::memory_order_relaxed)) ||
                                (last_in_use_us > 0 && (now_us - last_in_use_us) < IDLE_SLEEP_DELAY_US);

        if (!want_awake) {
            if (is_awake) {
                is_awake = false;
                s_panel_asleep.store(true, std::memory_order_relaxed);
                fade_backlight_to(0, 14, 20);
                xSemaphoreTake(s_lv_mutex, portMAX_DELAY);
                if (s_panel) {
                    esp_lcd_panel_disp_on_off(s_panel, false);
                }
                xSemaphoreGive(s_lv_mutex);
                ESP_LOGI(TAG, "Turntable idle -> display asleep (backlight 0%%)");
            }
            vTaskDelay(pdMS_TO_TICKS(150));
            continue;
        }

        const bool waking_now = !is_awake;
        if (waking_now) {
            ui_tick = 3; // Force immediate metadata/pill refresh before backlight fades in
        }

        xSemaphoreTake(s_lv_mutex, portMAX_DELAY);

        // Update metadata / art / pairing every ~120ms (3 frames) to stay ultra lightweight
        if (++ui_tick >= 3) {
            ui_tick = 0;
            std::string pin, title, artist, album;
            bool pair_prompt = false, has_art = false;
            uint32_t art_ver = 0;

            xSemaphoreTake(st.lock, portMAX_DELAY);
            pin = st.pairing_code;
            pair_prompt = st.pairing_window_prompt;
            title = st.track.title;
            artist = st.track.artist;
            album = st.track.album;
            has_art = st.track.has_art && st.art_rgb565 != nullptr;
            art_ver = st.track.art_version;

            if (art_ver != last_art_ver) {
                last_art_ver = art_ver;
                if (has_art && s_art_disp_buf) {
                    resize_art_to_card(st.art_rgb565, s_art_disp_buf);
                    xSemaphoreGive(st.lock);
                    TonalPalette pal = extract_material_you_palette(s_art_disp_buf, ART_CARD_SZ, ART_CARD_SZ);
                    apply_palette(pal);
                    s_art_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
                    s_art_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
                    s_art_dsc.header.w = ART_CARD_SZ;
                    s_art_dsc.header.h = ART_CARD_SZ;
                    s_art_dsc.header.stride = ART_CARD_SZ * 2;
                    s_art_dsc.data_size = ART_CARD_SZ * ART_CARD_SZ * 2;
                    s_art_dsc.data = reinterpret_cast<const uint8_t*>(s_art_disp_buf);
                    lv_image_set_src(s_art_img, &s_art_dsc);
                    lv_obj_clear_flag(s_art_img, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_add_flag(s_vinyl_wrap, LV_OBJ_FLAG_HIDDEN);
                    goto after_lock;
                } else {
                    xSemaphoreGive(st.lock);
                    apply_palette(default_palette());
                    lv_obj_add_flag(s_art_img, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_clear_flag(s_vinyl_wrap, LV_OBJ_FLAG_HIDDEN);
                    goto after_lock;
                }
            }
            xSemaphoreGive(st.lock);

        after_lock:
            // Status pill
            const char* p_txt = "READY";
            lv_color_t dot_col = lv_color_hex(0x8AB4F8);   // Google Blue
            lv_color_t pill_bg = lv_color_hex(0x232D3F);
            if (ss_stream) {
                p_txt = "ON AIR";
                dot_col = lv_color_hex(0x81C995);          // Google Green
                pill_bg = lv_color_hex(0x1D3326);
            } else if (sig) {
                p_txt = recognizing ? "IDENTIFYING" : "SPINNING";
                dot_col = lv_color_hex(0xFDD663);          // Google Yellow/Gold
                pill_bg = lv_color_hex(0x352D19);
            } else if (!usb_ok) {
                p_txt = "NO PREAMP";
                dot_col = lv_color_hex(0xF28B82);          // Google Coral Red
                pill_bg = lv_color_hex(0x3B2323);
            } else if (ss_conn) {
                p_txt = "SENDSPIN";
                dot_col = lv_color_hex(0x8AB4F8);
                pill_bg = lv_color_hex(0x232D3F);
            }
            if (last_pill_txt != p_txt) {
                last_pill_txt = p_txt;
                lv_label_set_text(s_pill_lbl, p_txt);
            }
            lv_obj_set_style_bg_color(s_pill_dot, dot_col, 0);
            lv_obj_set_style_bg_color(s_pill, pill_bg, 0);

            // Subtle secondary Wi-Fi dot
            lv_obj_set_style_bg_color(
                s_wifi_dot,
                wifi_ok ? lv_color_hex(0x81C995) : (ap_mode ? lv_color_hex(0xFDD663) : lv_color_hex(0x5F6368)),
                0);

            // Track text (never clips — smooth circular marquee!)
            std::string show_title = !title.empty() ? title : (sig ? "Vinyl Playing" : "Drop the Needle");
            std::string show_artist = !artist.empty()
                                          ? artist
                                          : (sig ? (recognizing ? "Listening via Shazam..." : "Live Analog Input")
                                                 : (usb_ok ? "ART USB Phono Ready" : "Connect USB Preamp"));
            std::string show_album = !album.empty() ? album : "";

            if (show_title != last_title) {
                last_title = show_title;
                lv_label_set_text(s_title_lbl, show_title.c_str());
            }
            if (show_artist != last_artist) {
                last_artist = show_artist;
                lv_label_set_text(s_artist_lbl, show_artist.c_str());
            }
            if (show_album != last_album) {
                last_album = show_album;
                lv_label_set_text(s_album_lbl, show_album.c_str());
            }

            // Secondary Wi-Fi setup chip ONLY when in AP mode & not actively playing audio
            bool show_ap_chip = ap_mode && !sig;
            if (show_ap_chip) {
                lv_obj_clear_flag(s_sub_wifi_pill, LV_OBJ_FLAG_HIDDEN);
                for (int i = 0; i < EQ_BARS; ++i) lv_obj_add_flag(s_eq_bars[i], LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_sub_wifi_pill, LV_OBJ_FLAG_HIDDEN);
                for (int i = 0; i < EQ_BARS; ++i) lv_obj_clear_flag(s_eq_bars[i], LV_OBJ_FLAG_HIDDEN);
            }

            // Sendspin Pairing Modal
            bool show_pair = (!pin.empty() || pair_prompt);
            if (show_pair != last_pair_vis || pin != last_pin) {
                last_pair_vis = show_pair;
                last_pin = pin;
                if (show_pair) {
                    lv_label_set_text(s_pair_pin, !pin.empty() ? pin.c_str() : "APPROVE");
                    lv_label_set_text(s_pair_sub, !pin.empty() ? "Enter PIN in Music Assistant"
                                                               : "Approve in turntable.local or press BOOT");
                    lv_obj_clear_flag(s_pair_overlay, LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_add_flag(s_pair_overlay, LV_OBJ_FLAG_HIDDEN);
                }
            }
        }

        // Smooth 25 FPS animations: live audio equalizer bars + spinning vinyl gleam
        float norm = std::clamp((rms_db + 62.0f) / 56.0f, 0.0f, 1.0f);
        smooth_level = smooth_level * 0.65f + norm * 0.35f;
        spin += (sig || ss_stream) ? 0.16f : 0.0f;
        if (spin > 6.28318f) spin -= 6.28318f;

        if (!lv_obj_has_flag(s_vinyl_wrap, LV_OBJ_FLAG_HIDDEN)) {
            if (sig || ss_stream) {
                int dx = static_cast<int>(std::cos(spin) * 38.0f);
                int dy = static_cast<int>(std::sin(spin) * 38.0f);
                lv_obj_align(s_vinyl_dot, LV_ALIGN_CENTER, dx, dy);
                lv_obj_clear_flag(s_vinyl_dot, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_vinyl_dot, LV_OBJ_FLAG_HIDDEN);
            }
        }

        if (!lv_obj_has_flag(s_eq_bars[0], LV_OBJ_FLAG_HIDDEN)) {
            static const float kProfile[EQ_BARS] = {0.55f, 0.78f, 0.95f, 1.0f, 0.88f, 0.96f, 0.84f, 0.92f, 0.70f, 0.50f};
            for (int i = 0; i < EQ_BARS; ++i) {
                float wave = 0.65f + 0.35f * std::sin(spin * 2.8f + static_cast<float>(i) * 0.95f);
                int h = 4 + static_cast<int>(smooth_level * kProfile[i] * wave * 28.0f);
                h = std::clamp(h, 4, 32);
                lv_obj_set_height(s_eq_bars[i], h);
                lv_obj_set_y(s_eq_bars[i], 154 - h);
            }
        }

        lv_timer_handler();
        if (waking_now) {
            if (s_panel) {
                esp_lcd_panel_disp_on_off(s_panel, true);
            }
            xSemaphoreGive(s_lv_mutex);
            is_awake = true;
            s_panel_asleep.store(false, std::memory_order_relaxed);
            uint8_t target_duty = static_cast<uint8_t>((static_cast<uint32_t>(s_target_brightness.load()) * 255U) / 100U);
            fade_backlight_to(target_duty, 10, 18);
            ESP_LOGI(TAG, "Display awake (brightness %u%%)", s_target_brightness.load());
        } else {
            xSemaphoreGive(s_lv_mutex);
        }
        vTaskDelay(pdMS_TO_TICKS(50)); // 20 FPS keeps EQ silky while cutting SPI/PSRAM bus load by 35%
    }
}

void display_st7789_set_brightness(uint8_t percent) {
    percent = std::clamp<uint8_t>(percent, 5, 100);
    s_target_brightness.store(percent, std::memory_order_relaxed);
    if (!s_panel_asleep.load(std::memory_order_relaxed)) {
        uint8_t duty = static_cast<uint8_t>((static_cast<uint32_t>(percent) * 255U) / 100U);
        set_backlight_duty_raw(duty);
    }
}

void display_st7789_wake(uint32_t hold_ms) {
    const int64_t until = esp_timer_get_time() + static_cast<int64_t>(hold_ms) * 1000LL;
    if (until > s_wake_until_us.load(std::memory_order_relaxed)) {
        s_wake_until_us.store(until, std::memory_order_relaxed);
    }
}

void display_st7789_apply_settings(uint8_t brightness, bool flip, bool invert, bool sleep_when_idle, int16_t gap_x, int16_t gap_y) {
    s_sleep_when_idle.store(sleep_when_idle, std::memory_order_relaxed);
    display_st7789_wake(15000);
    display_st7789_set_brightness(brightness);
    if (s_panel) {
        if (s_lv_mutex) xSemaphoreTake(s_lv_mutex, portMAX_DELAY);
        esp_lcd_panel_invert_color(s_panel, invert);
        esp_lcd_panel_swap_xy(s_panel, true);
        esp_lcd_panel_mirror(s_panel, !flip, flip);
        esp_lcd_panel_set_gap(s_panel, gap_x, gap_y);
        if (s_scr) lv_obj_invalidate(s_scr);
        if (s_lv_mutex) xSemaphoreGive(s_lv_mutex);
    }
}

void display_st7789_init() {
    auto cfg = app_config_get();
    s_lv_mutex = xSemaphoreCreateMutex();
    s_dma_done_sem = xSemaphoreCreateBinary();

    // PWM Backlight on GPIO 9
    ledc_timer_config_t bl_timer{};
    bl_timer.speed_mode = LEDC_LOW_SPEED_MODE;
    bl_timer.duty_resolution = LEDC_TIMER_8_BIT;
    bl_timer.timer_num = LEDC_TIMER_0;
    bl_timer.freq_hz = 5000;
    bl_timer.clk_cfg = LEDC_AUTO_CLK;
    ESP_ERROR_CHECK(ledc_timer_config(&bl_timer));

    ledc_channel_config_t bl_ch{};
    bl_ch.gpio_num = PIN_BL;
    bl_ch.speed_mode = LEDC_LOW_SPEED_MODE;
    bl_ch.channel = LEDC_CHANNEL_0;
    bl_ch.timer_sel = LEDC_TIMER_0;
    bl_ch.duty = 0;
    ESP_ERROR_CHECK(ledc_channel_config(&bl_ch));

    // SPI2 bus (20 MHz + internal DMA partial buffer for rock-solid transfers)
    spi_bus_config_t bus_cfg{};
    bus_cfg.sclk_io_num = PIN_SCLK;
    bus_cfg.mosi_io_num = PIN_MOSI;
    bus_cfg.miso_io_num = -1;
    bus_cfg.quadwp_io_num = -1;
    bus_cfg.quadhd_io_num = -1;
    bus_cfg.max_transfer_sz = LCD_W * LV_BUF_LINES * 2 + 64;
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_handle_t io_handle = nullptr;
    esp_lcd_panel_io_spi_config_t io_cfg{};
    io_cfg.dc_gpio_num = PIN_DC;
    io_cfg.cs_gpio_num = PIN_CS;
    io_cfg.pclk_hz = 16 * 1000 * 1000;
    io_cfg.lcd_cmd_bits = 8;
    io_cfg.lcd_param_bits = 8;
    io_cfg.spi_mode = 0;
    io_cfg.trans_queue_depth = 10;
    io_cfg.on_color_trans_done = lcd_trans_done_cb;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(
        static_cast<esp_lcd_spi_bus_handle_t>(SPI2_HOST), &io_cfg, &io_handle));

    esp_lcd_panel_dev_config_t panel_cfg{};
    panel_cfg.reset_gpio_num = PIN_RST;
    panel_cfg.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
    panel_cfg.bits_per_pixel = 16;
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io_handle, &panel_cfg, &s_panel));

    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    // Show boot screen briefly for 10s, then auto-sleep to 0% if idle
    s_wake_until_us.store(esp_timer_get_time() + 10'000'000LL, std::memory_order_relaxed);
    display_st7789_apply_settings(cfg.brightness, cfg.flip_display, cfg.invert_colors, cfg.sleep_when_idle, cfg.gap_x, cfg.gap_y);
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));

    // Allocate 144x144 art buffer in PSRAM
    s_art_disp_buf = static_cast<uint16_t*>(
        heap_caps_calloc(ART_CARD_SZ * ART_CARD_SZ, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));

    // Initialize LVGL 9 with an internal DMA draw buffer
    lv_init();
    s_disp = lv_display_create(LCD_W, LCD_H);
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);

    const size_t draw_buf_bytes = LCD_W * LV_BUF_LINES * 2;
    void* draw_buf1 = heap_caps_malloc(draw_buf_bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    // Flush waits synchronously on SPI DMA completion, so a single buffer is identical & saves +18 KB internal DRAM
    lv_display_set_buffers(s_disp, draw_buf1, nullptr, draw_buf_bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_disp, lv_disp_flush_cb);

    esp_timer_create_args_t tick_args{};
    tick_args.callback = lvgl_tick_cb;
    tick_args.name = "lvgl_tick";
    esp_timer_handle_t tick_timer = nullptr;
    ESP_ERROR_CHECK(esp_timer_create(&tick_args, &tick_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(tick_timer, 2000));

    build_material_you_ui();

    ESP_LOGI(TAG, "1.9\" ST7789 Material You LVGL 9 UI initialized (320x170, gap=%d,%d)", cfg.gap_x, cfg.gap_y);
    // Stack in Octal PSRAM (lvgl_ui never writes flash/NVS) frees +6 KB internal DRAM; prio 3 stays responsive
    if (xTaskCreatePinnedToCoreWithCaps(
            lvgl_ui_task, "lvgl_ui", 6144, nullptr, 3, nullptr, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        xTaskCreatePinnedToCore(lvgl_ui_task, "lvgl_ui", 6144, nullptr, 3, nullptr, 1);
    }
}

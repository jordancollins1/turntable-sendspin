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
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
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
static constexpr int LCD_GAP_X = 0;
static constexpr int LCD_GAP_Y = 35;

static esp_lcd_panel_handle_t s_panel = nullptr;
static uint16_t* s_fb = nullptr;
static uint16_t* s_dma_strip = nullptr;
static constexpr int DMA_STRIP_ROWS = 20;

// Helper: convert 8-bit RGB to byte-swapped RGB565 for SPI ST7789
static constexpr uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
    uint16_t c = static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    return static_cast<uint16_t>((c >> 8) | (c << 8));
}

// Warm vinyl color palette
static constexpr uint16_t COL_BG      = rgb565(14, 16, 18);
static constexpr uint16_t COL_CARD    = rgb565(26, 29, 33);
static constexpr uint16_t COL_BORDER  = rgb565(48, 52, 58);
static constexpr uint16_t COL_GOLD    = rgb565(233, 180, 76);
static constexpr uint16_t COL_INK     = rgb565(248, 245, 239);
static constexpr uint16_t COL_MUTED   = rgb565(155, 152, 146);
static constexpr uint16_t COL_GREEN   = rgb565(117, 214, 154);
static constexpr uint16_t COL_RED     = rgb565(239, 119, 112);
static constexpr uint16_t COL_BLUE    = rgb565(100, 175, 245);
static constexpr uint16_t COL_VINYL   = rgb565(24, 24, 26);
static constexpr uint16_t COL_GROOVE  = rgb565(45, 45, 50);

// Compact 5x7 ASCII font (characters 32..126)
static const uint8_t FONT5X7[][5] = {
    {0x00,0x00,0x00,0x00,0x00}, // ' '
    {0x00,0x00,0x5F,0x00,0x00}, // '!'
    {0x00,0x07,0x00,0x07,0x00}, // '"'
    {0x14,0x7F,0x14,0x7F,0x14}, // '#'
    {0x24,0x2A,0x7F,0x2A,0x12}, // '$'
    {0x23,0x13,0x08,0x64,0x62}, // '%'
    {0x36,0x49,0x55,0x22,0x50}, // '&'
    {0x00,0x05,0x03,0x00,0x00}, // '''
    {0x00,0x1C,0x22,0x41,0x00}, // '('
    {0x00,0x41,0x22,0x1C,0x00}, // ')'
    {0x14,0x08,0x3E,0x08,0x14}, // '*'
    {0x08,0x08,0x3E,0x08,0x08}, // '+'
    {0x00,0x50,0x30,0x00,0x00}, // ','
    {0x08,0x08,0x08,0x08,0x08}, // '-'
    {0x00,0x60,0x60,0x00,0x00}, // '.'
    {0x20,0x10,0x08,0x04,0x02}, // '/'
    {0x3E,0x51,0x49,0x45,0x3E}, // '0'
    {0x00,0x42,0x7F,0x40,0x00}, // '1'
    {0x42,0x61,0x51,0x49,0x46}, // '2'
    {0x21,0x41,0x45,0x4B,0x31}, // '3'
    {0x18,0x14,0x12,0x7F,0x10}, // '4'
    {0x27,0x45,0x45,0x45,0x39}, // '5'
    {0x3C,0x4A,0x49,0x49,0x30}, // '6'
    {0x01,0x71,0x09,0x05,0x03}, // '7'
    {0x36,0x49,0x49,0x49,0x36}, // '8'
    {0x06,0x49,0x49,0x29,0x1E}, // '9'
    {0x00,0x36,0x36,0x00,0x00}, // ':'
    {0x00,0x56,0x36,0x00,0x00}, // ';'
    {0x08,0x14,0x22,0x41,0x00}, // '<'
    {0x14,0x14,0x14,0x14,0x14}, // '='
    {0x00,0x41,0x22,0x14,0x08}, // '>'
    {0x02,0x01,0x51,0x09,0x06}, // '?'
    {0x32,0x49,0x79,0x41,0x3E}, // '@'
    {0x7E,0x11,0x11,0x11,0x7E}, // 'A'
    {0x7F,0x49,0x49,0x49,0x36}, // 'B'
    {0x3E,0x41,0x41,0x41,0x22}, // 'C'
    {0x7F,0x41,0x41,0x22,0x1C}, // 'D'
    {0x7F,0x49,0x49,0x49,0x41}, // 'E'
    {0x7F,0x09,0x09,0x09,0x01}, // 'F'
    {0x3E,0x41,0x49,0x49,0x7A}, // 'G'
    {0x7F,0x08,0x08,0x08,0x7F}, // 'H'
    {0x00,0x41,0x7F,0x41,0x00}, // 'I'
    {0x20,0x40,0x41,0x3F,0x01}, // 'J'
    {0x7F,0x08,0x14,0x22,0x41}, // 'K'
    {0x7F,0x40,0x40,0x40,0x40}, // 'L'
    {0x7F,0x02,0x0C,0x02,0x7F}, // 'M'
    {0x7F,0x04,0x08,0x10,0x7F}, // 'N'
    {0x3E,0x41,0x41,0x41,0x3E}, // 'O'
    {0x7F,0x09,0x09,0x09,0x06}, // 'P'
    {0x3E,0x41,0x51,0x21,0x5E}, // 'Q'
    {0x7F,0x09,0x19,0x29,0x46}, // 'R'
    {0x46,0x49,0x49,0x49,0x31}, // 'S'
    {0x01,0x01,0x7F,0x01,0x01}, // 'T'
    {0x3F,0x40,0x40,0x40,0x3F}, // 'U'
    {0x1F,0x20,0x40,0x20,0x1F}, // 'V'
    {0x3F,0x40,0x38,0x40,0x3F}, // 'W'
    {0x63,0x14,0x08,0x14,0x63}, // 'X'
    {0x07,0x08,0x70,0x08,0x07}, // 'Y'
    {0x61,0x51,0x49,0x45,0x43}, // 'Z'
    {0x00,0x7F,0x41,0x41,0x00}, // '['
    {0x02,0x04,0x08,0x10,0x20}, // '\'
    {0x00,0x41,0x41,0x7F,0x00}, // ']'
    {0x04,0x02,0x01,0x02,0x04}, // '^'
    {0x40,0x40,0x40,0x40,0x40}, // '_'
    {0x00,0x01,0x02,0x04,0x00}, // '`'
    {0x20,0x54,0x54,0x54,0x78}, // 'a'
    {0x7F,0x48,0x44,0x44,0x38}, // 'b'
    {0x38,0x44,0x44,0x44,0x20}, // 'c'
    {0x38,0x44,0x44,0x48,0x7F}, // 'd'
    {0x38,0x54,0x54,0x54,0x18}, // 'e'
    {0x08,0x7E,0x09,0x01,0x02}, // 'f'
    {0x0C,0x52,0x52,0x52,0x3E}, // 'g'
    {0x7F,0x08,0x04,0x04,0x78}, // 'h'
    {0x00,0x44,0x7D,0x40,0x00}, // 'i'
    {0x20,0x40,0x44,0x3D,0x00}, // 'j'
    {0x7F,0x10,0x28,0x44,0x00}, // 'k'
    {0x00,0x41,0x7F,0x40,0x00}, // 'l'
    {0x7C,0x04,0x18,0x04,0x78}, // 'm'
    {0x7C,0x08,0x04,0x04,0x78}, // 'n'
    {0x38,0x44,0x44,0x44,0x38}, // 'o'
    {0x7C,0x14,0x14,0x14,0x08}, // 'p'
    {0x08,0x14,0x14,0x18,0x7C}, // 'q'
    {0x7C,0x08,0x04,0x04,0x08}, // 'r'
    {0x48,0x54,0x54,0x54,0x20}, // 's'
    {0x04,0x3F,0x44,0x40,0x20}, // 't'
    {0x3C,0x40,0x40,0x20,0x7C}, // 'u'
    {0x1C,0x20,0x40,0x20,0x1C}, // 'v'
    {0x3C,0x40,0x30,0x40,0x3C}, // 'w'
    {0x44,0x28,0x10,0x28,0x44}, // 'x'
    {0x0C,0x50,0x50,0x50,0x3C}, // 'y'
    {0x44,0x64,0x54,0x4C,0x44}, // 'z'
    {0x00,0x08,0x36,0x41,0x00}, // '{'
    {0x00,0x00,0x7F,0x00,0x00}, // '|'
    {0x00,0x41,0x36,0x08,0x00}, // '}'
    {0x10,0x08,0x08,0x10,0x08}, // '~'
};

static inline void put_px(int x, int y, uint16_t c) {
    if (x >= 0 && x < LCD_W && y >= 0 && y < LCD_H) {
        s_fb[y * LCD_W + x] = c;
    }
}

static void fill_rect(int x, int y, int w, int h, uint16_t c) {
    int x0 = std::max(0, x);
    int y0 = std::max(0, y);
    int x1 = std::min(LCD_W, x + w);
    int y1 = std::min(LCD_H, y + h);
    for (int row = y0; row < y1; ++row) {
        uint16_t* dst = s_fb + row * LCD_W + x0;
        for (int col = x0; col < x1; ++col) {
            *dst++ = c;
        }
    }
}

static void draw_rect(int x, int y, int w, int h, uint16_t c) {
    fill_rect(x, y, w, 1, c);
    fill_rect(x, y + h - 1, w, 1, c);
    fill_rect(x, y, 1, h, c);
    fill_rect(x + w - 1, y, 1, h, c);
}

static void fill_circle(int cx, int cy, int r, uint16_t c) {
    for (int dy = -r; dy <= r; ++dy) {
        int span = static_cast<int>(std::sqrt(static_cast<float>(r * r - dy * dy)));
        fill_rect(cx - span, cy + dy, span * 2 + 1, 1, c);
    }
}

static void draw_circle(int cx, int cy, int r, uint16_t c) {
    int x = r, y = 0, err = 1 - r;
    while (x >= y) {
        put_px(cx + x, cy + y, c); put_px(cx + y, cy + x, c);
        put_px(cx - y, cy + x, c); put_px(cx - x, cy + y, c);
        put_px(cx - x, cy - y, c); put_px(cx - y, cy - x, c);
        put_px(cx + y, cy - x, c); put_px(cx + x, cy - y, c);
        y++;
        if (err < 0) err += 2 * y + 1;
        else { x--; err += 2 * (y - x + 1); }
    }
}

static void draw_char(int x, int y, char ch, uint16_t col, int scale) {
    if (ch < 32 || ch > 126) ch = '?';
    const uint8_t* glyph = FONT5X7[ch - 32];
    for (int col_i = 0; col_i < 5; ++col_i) {
        uint8_t bits = glyph[col_i];
        for (int row_i = 0; row_i < 7; ++row_i) {
            if (bits & (1U << row_i)) {
                fill_rect(x + col_i * scale, y + row_i * scale, scale, scale, col);
            }
        }
    }
}

static void draw_text(int x, int y, const std::string& text, uint16_t col, int scale, int max_w) {
    const int adv = 6 * scale;
    int cx = x;
    for (size_t i = 0; i < text.size(); ++i) {
        if (max_w > 0 && (cx + adv > x + max_w)) {
            if (cx + 3 * scale <= x + max_w) {
                draw_char(cx, y, '.', col, scale);
            }
            break;
        }
        draw_char(cx, y, text[i], col, scale);
        cx += adv;
    }
}

// Wraps text across up to max_lines lines within max_w pixels
static int draw_wrapped(int x, int y, const std::string& text, uint16_t col, int scale, int max_w, int max_lines) {
    const int adv = 6 * scale;
    const int line_h = 8 * scale + 3;
    const int max_chars = std::max(1, max_w / adv);

    size_t pos = 0;
    int line = 0;
    while (pos < text.size() && line < max_lines) {
        while (pos < text.size() && text[pos] == ' ') pos++;
        if (pos >= text.size()) break;

        size_t take = std::min(static_cast<size_t>(max_chars), text.size() - pos);
        if (pos + take < text.size() && line < max_lines - 1) {
            size_t sp = text.rfind(' ', pos + take);
            if (sp != std::string::npos && sp > pos) {
                take = sp - pos;
            }
        }
        std::string slice = text.substr(pos, take);
        if (line == max_lines - 1 && pos + take < text.size() && slice.size() >= 2) {
            slice[slice.size() - 1] = '.';
            slice[slice.size() - 2] = '.';
        }
        draw_text(x, y + line * line_h, slice, col, scale, max_w);
        pos += take;
        line++;
    }
    return line * line_h;
}

static void draw_vinyl_icon(int x, int y, int size, bool spinning, float angle) {
    const int cx = x + size / 2;
    const int cy = y + size / 2;
    const int r = size / 2 - 4;
    fill_circle(cx, cy, r, COL_VINYL);
    draw_circle(cx, cy, r, COL_BORDER);
    draw_circle(cx, cy, r - 12, COL_GROOVE);
    draw_circle(cx, cy, r - 24, COL_GROOVE);
    draw_circle(cx, cy, r - 36, COL_GROOVE);

    // Subtle sheen dot rotating when spinning
    if (spinning) {
        int sx = cx + static_cast<int>(std::cos(angle) * (r - 18));
        int sy = cy + static_cast<int>(std::sin(angle) * (r - 18));
        fill_circle(sx, sy, 3, COL_GOLD);
    }

    // Center label & spindle hole
    fill_circle(cx, cy, 24, spinning ? COL_GOLD : rgb565(90, 74, 42));
    fill_circle(cx, cy, 5, COL_BG);
}

static void render_frame(float spin_angle) {
    fill_rect(0, 0, LCD_W, LCD_H, COL_BG);

    auto& st = app_state();
    bool ap_mode = st.ap_mode.load(std::memory_order_relaxed);
    bool wifi_ok = st.wifi_connected.load(std::memory_order_relaxed);
    bool usb_ok = st.usb_connected.load(std::memory_order_relaxed);
    bool sig = st.signal_present.load(std::memory_order_relaxed);
    bool ss_conn = st.sendspin_connected.load(std::memory_order_relaxed);
    bool ss_stream = st.sendspin_streaming.load(std::memory_order_relaxed);
    bool recognizing = st.recognizing.load(std::memory_order_relaxed);
    float rms_db = st.rms_dbfs.load(std::memory_order_relaxed);

    std::string ip, ap_ssid, pin;
    bool pair_prompt = false;
    TrackInfo track;
    bool has_art = false;

    xSemaphoreTake(st.lock, portMAX_DELAY);
    ip = st.ip_addr;
    ap_ssid = st.ap_ssid;
    pin = st.pairing_code;
    pair_prompt = st.pairing_window_prompt;
    track = st.track;
    has_art = track.has_art && st.art_rgb565 != nullptr;

    // 1. AP Setup Captive Portal Screen
    if (ap_mode) {
        xSemaphoreGive(st.lock);
        draw_rect(6, 6, LCD_W - 12, LCD_H - 12, COL_GOLD);
        draw_text(20, 20, "WIFI SETUP MODE", COL_GOLD, 2, LCD_W - 40);
        draw_text(20, 56, "1. Connect phone/PC to Wi-Fi:", COL_MUTED, 1, LCD_W - 40);
        draw_text(20, 72, ap_ssid.empty() ? "Turntable-Setup" : ap_ssid, COL_INK, 2, LCD_W - 40);
        draw_text(20, 106, "2. Open browser if portal doesn't pop up:", COL_MUTED, 1, LCD_W - 40);
        draw_text(20, 122, "http://192.168.4.1", COL_GREEN, 2, LCD_W - 40);
        return;
    }

    // 2. Sendspin Pairing PIN / Gesture Overlay
    if (!pin.empty() || pair_prompt) {
        xSemaphoreGive(st.lock);
        draw_rect(8, 8, LCD_W - 16, LCD_H - 16, COL_GOLD);
        draw_text(24, 22, "SENDSPIN PAIRING", COL_GOLD, 2, LCD_W - 48);
        if (!pin.empty()) {
            draw_text(24, 58, "Enter PIN in Music Assistant:", COL_MUTED, 1, LCD_W - 48);
            draw_text(52, 82, pin, COL_INK, 4, LCD_W - 60);
        } else {
            draw_text(24, 66, "Music Assistant wants to pair.", COL_INK, 1, LCD_W - 48);
            draw_text(24, 92, "Press BOOT button or click", COL_GOLD, 1, LCD_W - 48);
            draw_text(24, 108, "Approve in the Web UI.", COL_GOLD, 1, LCD_W - 48);
        }
        draw_text(24, 144, "http://" + ip, COL_MUTED, 1, LCD_W - 48);
        return;
    }

    // 3. Main Now-Playing Screen (Left 160x160 Art/Vinyl | Right 150x160 Info + VU)
    if (has_art) {
        for (int row = 0; row < ART_HEIGHT; ++row) {
            memcpy(s_fb + (5 + row) * LCD_W + 5,
                   st.art_rgb565 + row * ART_WIDTH,
                   ART_WIDTH * sizeof(uint16_t));
        }
        draw_rect(4, 4, ART_WIDTH + 2, ART_HEIGHT + 2, COL_BORDER);
    }
    xSemaphoreGive(st.lock);

    if (!has_art) {
        fill_rect(5, 5, ART_WIDTH, ART_HEIGHT, COL_CARD);
        draw_rect(4, 4, ART_WIDTH + 2, ART_HEIGHT + 2, COL_BORDER);
        draw_vinyl_icon(5, 5, ART_WIDTH, sig || ss_stream, spin_angle);
    }

    const int rx = 172;
    const int rw = LCD_W - rx - 6; // 142 px

    // Top status pill
    uint16_t badge_col = COL_MUTED;
    std::string badge_txt = "IDLE";
    if (!usb_ok) {
        badge_col = COL_RED;
        badge_txt = "NO USB PREAMP";
    } else if (ss_stream) {
        badge_col = COL_GREEN;
        badge_txt = "ON AIR";
    } else if (sig) {
        badge_col = COL_GOLD;
        badge_txt = "SPINNING";
    } else if (ss_conn) {
        badge_col = COL_BLUE;
        badge_txt = "READY";
    }
    fill_circle(rx + 5, 13, 4, badge_col);
    draw_text(rx + 14, 9, badge_txt, badge_col, 1, rw - 14);

    // Track title / artist / album
    if (!track.title.empty()) {
        int used = draw_wrapped(rx, 28, track.title, COL_INK, 2, rw, 2);
        int ay = 28 + used + 6;
        if (!track.artist.empty()) {
            ay += draw_wrapped(rx, ay, track.artist, COL_GOLD, 1, rw, 2) + 4;
        }
        if (!track.album.empty() && ay < 118) {
            draw_wrapped(rx, ay, track.album, COL_MUTED, 1, rw, 2);
        }
    } else {
        draw_text(rx, 36, sig ? (recognizing ? "Identifying..." : "Vinyl Playing") : "Drop Needle",
                  COL_INK, 1, rw);
        draw_text(rx, 54, ss_conn ? "Sendspin Connected" : (wifi_ok ? "Waiting for MA" : "Connecting Wi-Fi"),
                  COL_MUTED, 1, rw);
        if (!usb_ok) {
            draw_text(rx, 74, "Plug in ART preamp", COL_RED, 1, rw);
        }
    }

    // Live VU meter bar (y = 132..144)
    const int vu_y = 134;
    const int vu_h = 10;
    fill_rect(rx, vu_y, rw, vu_h, COL_CARD);
    draw_rect(rx, vu_y, rw, vu_h, COL_BORDER);
    float norm = std::clamp((rms_db + 65.0f) / 65.0f, 0.0f, 1.0f);
    int bar_w = static_cast<int>(norm * (rw - 2));
    if (bar_w > 0) {
        int green_w = std::min(bar_w, (rw * 70) / 100);
        int gold_w = std::min(bar_w, (rw * 90) / 100) - green_w;
        int red_w = bar_w - green_w - std::max(0, gold_w);
        fill_rect(rx + 1, vu_y + 1, green_w, vu_h - 2, COL_GREEN);
        if (gold_w > 0) fill_rect(rx + 1 + green_w, vu_y + 1, gold_w, vu_h - 2, COL_GOLD);
        if (red_w > 0)  fill_rect(rx + 1 + green_w + gold_w, vu_y + 1, red_w, vu_h - 2, COL_RED);
    }

    // Footer: IP address
    std::string footer = wifi_ok ? ip : "No Wi-Fi";
    draw_text(rx, 152, footer, COL_MUTED, 1, rw);
}

static void display_task(void*) {
    float angle = 0.0f;
    while (true) {
        if (s_panel && s_fb && s_dma_strip) {
            angle += 0.25f;
            if (angle > 6.28318f) angle -= 6.28318f;
            render_frame(angle);
            for (int y = 0; y < LCD_H; y += DMA_STRIP_ROWS) {
                int rows = std::min(DMA_STRIP_ROWS, LCD_H - y);
                memcpy(s_dma_strip, s_fb + y * LCD_W, static_cast<size_t>(rows * LCD_W) * sizeof(uint16_t));
                esp_lcd_panel_draw_bitmap(s_panel, 0, y, LCD_W, y + rows, s_dma_strip);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100)); // Smooth 10 FPS VU + spinning vinyl
    }
}

void display_st7789_set_brightness(uint8_t percent) {
    percent = std::clamp<uint8_t>(percent, 5, 100);
    uint32_t duty = (percent * 255U) / 100U;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

void display_st7789_apply_settings(uint8_t brightness, bool flip, bool invert) {
    display_st7789_set_brightness(brightness);
    if (s_panel) {
        esp_lcd_panel_invert_color(s_panel, invert);
        esp_lcd_panel_swap_xy(s_panel, true);
        esp_lcd_panel_mirror(s_panel, !flip, flip);
        esp_lcd_panel_set_gap(s_panel, LCD_GAP_X, LCD_GAP_Y);
    }
}

void display_st7789_init() {
    auto cfg = app_config_get();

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

    // SPI2 bus
    spi_bus_config_t bus_cfg{};
    bus_cfg.sclk_io_num = PIN_SCLK;
    bus_cfg.mosi_io_num = PIN_MOSI;
    bus_cfg.miso_io_num = -1;
    bus_cfg.quadwp_io_num = -1;
    bus_cfg.quadhd_io_num = -1;
    bus_cfg.max_transfer_sz = LCD_W * DMA_STRIP_ROWS * 2 + 64;
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_handle_t io_handle = nullptr;
    esp_lcd_panel_io_spi_config_t io_cfg{};
    io_cfg.dc_gpio_num = PIN_DC;
    io_cfg.cs_gpio_num = PIN_CS;
    io_cfg.pclk_hz = 20 * 1000 * 1000;
    io_cfg.lcd_cmd_bits = 8;
    io_cfg.lcd_param_bits = 8;
    io_cfg.spi_mode = 0;
    io_cfg.trans_queue_depth = 10;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(
        static_cast<esp_lcd_spi_bus_handle_t>(SPI2_HOST), &io_cfg, &io_handle));

    esp_lcd_panel_dev_config_t panel_cfg{};
    panel_cfg.reset_gpio_num = PIN_RST;
    panel_cfg.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
    panel_cfg.bits_per_pixel = 16;
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io_handle, &panel_cfg, &s_panel));

    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    display_st7789_apply_settings(cfg.brightness, cfg.flip_display, cfg.invert_colors);
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));

    s_fb = static_cast<uint16_t*>(
        heap_caps_calloc(LCD_W * LCD_H, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_fb) {
        s_fb = static_cast<uint16_t*>(calloc(LCD_W * LCD_H, sizeof(uint16_t)));
    }
    s_dma_strip = static_cast<uint16_t*>(
        heap_caps_malloc(LCD_W * DMA_STRIP_ROWS * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));

    ESP_LOGI(TAG, "1.9\" ST7789 initialized (320x170 landscape, SPI2 20MHz DMA)");
    xTaskCreatePinnedToCore(display_task, "st7789_ui", 4096, nullptr, 2, nullptr, 1);
}

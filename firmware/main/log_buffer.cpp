#include "log_buffer.hpp"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

static constexpr size_t LOG_RING_SIZE = 16384; // 16 KB rolling log in PSRAM

static char* s_ring = nullptr;
static size_t s_write_pos = 0;
static size_t s_filled = 0;
static SemaphoreHandle_t s_lock = nullptr;
static vprintf_like_t s_orig_vprintf = nullptr;

static int ring_vprintf(const char* fmt, va_list args) {
    char line[384];
    va_list copy;
    va_copy(copy, args);
    int len = vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);

    if (len > 0 && s_ring && s_lock && !xPortInIsrContext()) {
        size_t n = std::min<size_t>(static_cast<size_t>(len), sizeof(line) - 1);
        if (xSemaphoreTake(s_lock, 0) == pdTRUE) {
            for (size_t i = 0; i < n; ++i) {
                s_ring[s_write_pos] = line[i];
                s_write_pos = (s_write_pos + 1) % LOG_RING_SIZE;
                if (s_filled < LOG_RING_SIZE) s_filled++;
            }
            xSemaphoreGive(s_lock);
        }
    }

    return s_orig_vprintf ? s_orig_vprintf(fmt, args) : len;
}

void log_buffer_init() {
    if (s_ring) return;
    s_lock = xSemaphoreCreateMutex();
    s_ring = static_cast<char*>(
        heap_caps_calloc(LOG_RING_SIZE, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_ring) {
        s_ring = static_cast<char*>(calloc(LOG_RING_SIZE, 1));
    }
    s_orig_vprintf = esp_log_set_vprintf(ring_vprintf);
}

std::string log_buffer_snapshot() {
    if (!s_ring || !s_lock) return "";
    std::string out;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    out.reserve(s_filled);
    size_t start = (s_write_pos + LOG_RING_SIZE - s_filled) % LOG_RING_SIZE;
    size_t first = std::min(s_filled, LOG_RING_SIZE - start);
    out.append(s_ring + start, first);
    if (first < s_filled) {
        out.append(s_ring, s_filled - first);
    }
    xSemaphoreGive(s_lock);
    return out;
}

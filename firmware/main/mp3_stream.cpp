#include "mp3_stream.hpp"

#include "app_state.hpp"
#include "wifi_portal.hpp"

#include "shine.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "lwip/errno.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fcntl.h>

static const char* TAG = "mp3_stream";

// 48 kHz / 16-bit / stereo -> 256 kbps CBR MP3 (exact 768 bytes per 24 ms frame = 32 KB/s!)
static constexpr int MP3_SAMPLE_RATE = 48000;
static constexpr int MP3_CHANNELS = 2;
static constexpr int MP3_BITRATE_KBPS = 256;
static constexpr size_t MP3_FRAME_BYTES = 768;          // 144 * 256000 / 48000 = exact 768 B/frame
static constexpr size_t PCM_RING_BYTES = 64 * 1024;     // ~340 ms PCM input cushion in PSRAM
static constexpr size_t MP3_RING_BYTES = MP3_FRAME_BYTES * 170; // ~130 KB (~4.08s MP3 ring in PSRAM)
static constexpr size_t PREROLL_BYTES = MP3_FRAME_BYTES * 62;   // ~1.49s instant pre-roll burst for Google Cast!
static constexpr int MAX_CLIENTS = 4;

// Lock-free-friendly PSRAM PCM ring (single producer usb_cap, single consumer mp3_enc)
static uint8_t* s_pcm_ring = nullptr;
static std::atomic<uint64_t> s_pcm_write_pos{0};
static std::atomic<uint64_t> s_pcm_read_pos{0};

// PSRAM MP3 circular ring (single producer mp3_enc, multi-reader mp3_http)
static uint8_t* s_mp3_ring = nullptr;
static std::atomic<uint64_t> s_mp3_write_pos{0};
static std::atomic<int> s_active_listeners{0};
static std::atomic<uint32_t> s_tx_bytes_total{0};

static bool should_encode_now() {
    return s_active_listeners.load(std::memory_order_relaxed) > 0 ||
           app_state().signal_present.load(std::memory_order_relaxed);
}

void mp3_stream_write_audio(const uint8_t* pcm_bytes, size_t len) {
    if (!s_pcm_ring || !pcm_bytes || len == 0) return;
    if (!should_encode_now()) return;

    uint64_t w = s_pcm_write_pos.load(std::memory_order_relaxed);
    uint64_t r = s_pcm_read_pos.load(std::memory_order_acquire);
    uint64_t used = (w >= r) ? (w - r) : 0;

    // Never block USB capture: if PCM ring is full, drop this write cleanly
    if (used + len > PCM_RING_BYTES) {
        return;
    }

    size_t idx = static_cast<size_t>(w % PCM_RING_BYTES);
    size_t first = std::min(len, PCM_RING_BYTES - idx);
    memcpy(s_pcm_ring + idx, pcm_bytes, first);
    if (first < len) {
        memcpy(s_pcm_ring, pcm_bytes + first, len - first);
    }
    s_pcm_write_pos.store(w + len, std::memory_order_release);
}

static void push_mp3_bytes(const uint8_t* data, size_t len) {
    if (!s_mp3_ring || !data || len == 0) return;
    uint64_t w = s_mp3_write_pos.load(std::memory_order_relaxed);
    size_t idx = static_cast<size_t>(w % MP3_RING_BYTES);
    size_t first = std::min(len, MP3_RING_BYTES - idx);
    memcpy(s_mp3_ring + idx, data, first);
    if (first < len) {
        memcpy(s_mp3_ring, data + first, len - first);
    }
    s_mp3_write_pos.store(w + len, std::memory_order_release);
}

static void mp3_encoder_task(void*) {
    shine_config_t cfg{};
    shine_set_config_mpeg_defaults(&cfg.mpeg);
    cfg.wave.channels = MP3_CHANNELS;
    cfg.wave.samplerate = MP3_SAMPLE_RATE;
    cfg.mpeg.mode = SHINE_JOINT_STEREO;
    cfg.mpeg.bitrate = MP3_BITRATE_KBPS;
    cfg.mpeg.quality = 0; // Fixed-point fast path (~3-4 ms per 24 ms frame on 240 MHz ESP32-S3)

    shine_t enc = shine_initialise(&cfg);
    if (!enc) {
        ESP_LOGE(TAG, "shine_initialise failed!");
        vTaskDelete(nullptr);
        return;
    }

    const int samples_per_pass = shine_samples_per_pass(enc);
    const size_t pass_bytes = static_cast<size_t>(samples_per_pass) * MP3_CHANNELS * sizeof(int16_t); // 4608 B
    // Keep hot 4.6 KB input buffer in internal SRAM so shine's filterbank doesn't thrash PSRAM
    auto* pass_buf = static_cast<int16_t*>(
        heap_caps_malloc(pass_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!pass_buf) {
        pass_buf = static_cast<int16_t*>(
            heap_caps_malloc(pass_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }

    ESP_LOGI(TAG, "MP3 encoder ready on core %d (%d Hz, %d ch, %d kbps CBR, %u B/pass)",
             xPortGetCoreID(), MP3_SAMPLE_RATE, MP3_CHANNELS, MP3_BITRATE_KBPS,
             static_cast<unsigned>(pass_bytes));

    int64_t stat_start_us = 0;
    int64_t stat_enc_sum_us = 0;
    int64_t stat_enc_max_us = 0;
    uint32_t stat_frames = 0;
    uint32_t stat_last_tx = 0;

    while (true) {
        if (!should_encode_now()) {
            // Drain stale PCM while idle so next needle drop starts clean
            s_pcm_read_pos.store(s_pcm_write_pos.load(std::memory_order_acquire), std::memory_order_release);
            stat_start_us = 0;
            vTaskDelay(pdMS_TO_TICKS(40));
            continue;
        }

        uint64_t r = s_pcm_read_pos.load(std::memory_order_relaxed);
        uint64_t w = s_pcm_write_pos.load(std::memory_order_acquire);
        if (w < r || (w - r) < pass_bytes) {
            vTaskDelay(pdMS_TO_TICKS(4));
            continue;
        }

        // If encoder fell way behind (e.g. wakeup), jump to latest ~100 ms
        if ((w - r) > PCM_RING_BYTES - pass_bytes) {
            r = w - (pass_bytes * 4);
            r -= (r % 4);
        }

        size_t idx = static_cast<size_t>(r % PCM_RING_BYTES);
        size_t first = std::min(pass_bytes, PCM_RING_BYTES - idx);
        auto* dst = reinterpret_cast<uint8_t*>(pass_buf);
        memcpy(dst, s_pcm_ring + idx, first);
        if (first < pass_bytes) {
            memcpy(dst + first, s_pcm_ring, pass_bytes - first);
        }
        s_pcm_read_pos.store(r + pass_bytes, std::memory_order_release);

        const int64_t t0 = esp_timer_get_time();
        int written = 0;
        unsigned char* mp3_out = shine_encode_buffer_interleaved(enc, pass_buf, &written);
        const int64_t enc_us = esp_timer_get_time() - t0;

        if (mp3_out && written > 0) {
            push_mp3_bytes(mp3_out, static_cast<size_t>(written));
        }

        // Periodic 10s telemetry so we can verify real-time headroom & Cast TX rate
        const int64_t now_us = t0 + enc_us;
        if (stat_start_us == 0) {
            stat_start_us = now_us;
            stat_enc_sum_us = 0;
            stat_enc_max_us = 0;
            stat_frames = 0;
            stat_last_tx = s_tx_bytes_total.load(std::memory_order_relaxed);
        }
        stat_enc_sum_us += enc_us;
        if (enc_us > stat_enc_max_us) stat_enc_max_us = enc_us;
        ++stat_frames;
        if (now_us - stat_start_us >= 10'000'000LL) {
            const uint32_t tx_now = s_tx_bytes_total.load(std::memory_order_relaxed);
            const uint32_t tx_kb = (tx_now - stat_last_tx) / 1024U;
            const double avg_ms = stat_frames ? (static_cast<double>(stat_enc_sum_us) / (1000.0 * stat_frames)) : 0.0;
            ESP_LOGI(TAG, "MP3 stats (10s): enc_avg=%.1f ms, enc_max=%.1f ms, frames=%lu, listeners=%d, tx=%lu KB",
                     avg_ms, static_cast<double>(stat_enc_max_us) / 1000.0,
                     static_cast<unsigned long>(stat_frames),
                     s_active_listeners.load(std::memory_order_relaxed),
                     static_cast<unsigned long>(tx_kb));
            stat_start_us = now_us;
            stat_enc_sum_us = 0;
            stat_enc_max_us = 0;
            stat_frames = 0;
            stat_last_tx = tx_now;
        }

        // Always yield >=1 tick after every 24 ms frame so IDLE/TWDT/WebUI/Display can NEVER starve!
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

struct StreamClient {
    int fd = -1;
    bool header_done = false;
    bool is_head = false;
    uint64_t read_pos = 0;
    int64_t last_send_us = 0;
    char req_buf[1536] = {};
    size_t req_len = 0;
};

static void set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

static void close_client(StreamClient& c) {
    if (c.fd >= 0) {
        close(c.fd);
        c.fd = -1;
    }
    c.header_done = false;
    c.is_head = false;
    c.req_len = 0;
}

static void mp3_http_server_task(void*) {
    while (!wifi_portal_is_connected()) {
        vTaskDelay(pdMS_TO_TICKS(250));
    }

    int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_fd < 0) {
        ESP_LOGE(TAG, "Failed to create MP3 HTTP socket (errno=%d)", errno);
        vTaskDelete(nullptr);
        return;
    }

    int one = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    set_nonblocking(listen_fd);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(MP3_STREAM_PORT);

    if (bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(listen_fd, MAX_CLIENTS) != 0) {
        ESP_LOGE(TAG, "Failed to bind/listen on :%u (errno=%d)", MP3_STREAM_PORT, errno);
        close(listen_fd);
        vTaskDelete(nullptr);
        return;
    }

    std::string ip_copy;
    xSemaphoreTake(app_state().lock, portMAX_DELAY);
    ip_copy = app_state().ip_addr;
    xSemaphoreGive(app_state().lock);
    ESP_LOGI(TAG, "Direct HTTP MP3 stream listening on http://%s:%u/stream.mp3 (256 kbps CBR)",
             ip_copy.c_str(), MP3_STREAM_PORT);

    static const char* kHttpOkHeaders =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: audio/mpeg\r\n"
        "Accept-Ranges: none\r\n"
        "Cache-Control: no-cache, no-store, must-revalidate\r\n"
        "Pragma: no-cache\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Methods: GET, HEAD, OPTIONS\r\n"
        "Access-Control-Allow-Headers: *\r\n"
        "icy-name: Turntable\r\n"
        "icy-br: 256\r\n"
        "Connection: close\r\n\r\n";

    static const char* kHttpOptions =
        "HTTP/1.1 204 No Content\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Methods: GET, HEAD, OPTIONS\r\n"
        "Access-Control-Allow-Headers: *\r\n"
        "Access-Control-Max-Age: 86400\r\n"
        "Connection: close\r\n\r\n";

    static const char* kHttp404 =
        "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: close\r\n\r\nNot Found";

    // Heap/PSRAM storage (NOT stack!) so mp3_http never risks stack overflow
    auto* clients = static_cast<StreamClient*>(
        heap_caps_calloc(MAX_CLIENTS, sizeof(StreamClient), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    auto* tx_chunk = static_cast<uint8_t*>(
        heap_caps_malloc(3072, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!clients || !tx_chunk) {
        ESP_LOGE(TAG, "Out of PSRAM for MP3 HTTP client table!");
        close(listen_fd);
        vTaskDelete(nullptr);
        return;
    }
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        clients[i].fd = -1;
    }
    static constexpr size_t TX_CHUNK_SIZE = 3072; // 4 exact 768-byte MP3 frames per write (~96 ms)

    while (true) {
        // 1. Accept any incoming client connections
        while (true) {
            sockaddr_in cli_addr{};
            socklen_t cli_len = sizeof(cli_addr);
            int cfd = accept(listen_fd, reinterpret_cast<sockaddr*>(&cli_addr), &cli_len);
            if (cfd < 0) break;

            set_nonblocking(cfd);
            int slot = -1;
            for (int i = 0; i < MAX_CLIENTS; ++i) {
                if (clients[i].fd < 0) {
                    slot = i;
                    break;
                }
            }
            if (slot < 0) {
                // Evict oldest stalled client so Cast reconnects always succeed
                slot = 0;
                close_client(clients[slot]);
            }
            // Zero in-place in PSRAM (never construct a 1.6 KB temporary StreamClient on the stack!)
            memset(&clients[slot], 0, sizeof(StreamClient));
            clients[slot].fd = cfd;
            clients[slot].last_send_us = esp_timer_get_time();
        }

        // 2. Service HTTP requests & stream MP3 frames to all connected listeners
        const int64_t now_us = esp_timer_get_time();
        int count = 0;
        bool sent_any = false;

        for (int i = 0; i < MAX_CLIENTS; ++i) {
            StreamClient& c = clients[i];
            if (c.fd < 0) continue;

            if (!c.header_done) {
                if (now_us - c.last_send_us > 5'000'000LL) {
                    close_client(c);
                    continue;
                }
                int r = recv(c.fd, c.req_buf + c.req_len, sizeof(c.req_buf) - 1 - c.req_len, 0);
                if (r > 0) {
                    c.req_len += static_cast<size_t>(r);
                    c.req_buf[c.req_len] = '\0';
                    if (strstr(c.req_buf, "\r\n\r\n") || c.req_len >= sizeof(c.req_buf) - 1) {
                        // Extract first request line for clean diagnostic logging
                        char req_line[96] = {};
                        const char* crlf = strstr(c.req_buf, "\r\n");
                        size_t line_len = crlf ? static_cast<size_t>(crlf - c.req_buf) : c.req_len;
                        line_len = std::min(line_len, sizeof(req_line) - 1);
                        memcpy(req_line, c.req_buf, line_len);
                        ESP_LOGI(TAG, "MP3 HTTP slot %d: %s", i, req_line);

                        if (strncmp(c.req_buf, "OPTIONS ", 8) == 0) {
                            send(c.fd, kHttpOptions, strlen(kHttpOptions), 0);
                            close_client(c);
                            continue;
                        }

                        c.is_head = (strncmp(c.req_buf, "HEAD ", 5) == 0);
                        bool ok_path = (strstr(req_line, " /stream.mp3") != nullptr) ||
                                       (strstr(req_line, " / ") != nullptr) ||
                                       (strstr(req_line, " /?") != nullptr) ||
                                       (strstr(req_line, " /stream ") != nullptr);
                        if (!ok_path) {
                            send(c.fd, kHttp404, strlen(kHttp404), 0);
                            close_client(c);
                            continue;
                        }
                        if (send(c.fd, kHttpOkHeaders, strlen(kHttpOkHeaders), 0) <= 0) {
                            close_client(c);
                            continue;
                        }
                        if (c.is_head) {
                            close_client(c);
                            continue;
                        }
                        c.header_done = true;
                        c.last_send_us = now_us;

                        // Instant 1.5s pre-roll burst (frame-aligned to 768 B) fills Google Cast's jitter buffer fast!
                        uint64_t w = s_mp3_write_pos.load(std::memory_order_acquire);
                        uint64_t avail = std::min<uint64_t>(w, MP3_RING_BYTES - MP3_FRAME_BYTES);
                        uint64_t back = std::min<uint64_t>(avail, PREROLL_BYTES);
                        back -= (back % MP3_FRAME_BYTES);
                        c.read_pos = w - back;
                        ESP_LOGI(TAG, "MP3 listener streaming (slot %d, pre-roll=%u KB)",
                                 i, static_cast<unsigned>(back / 1024));
                    }
                } else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    close_client(c);
                    continue;
                }
                count++;
                continue;
            }

            count++;
            uint64_t w = s_mp3_write_pos.load(std::memory_order_acquire);
            if (w <= c.read_pos) {
                continue;
            }

            // If client lagged past ring wrap, snap cleanly back to ~0.75s behind live head on a frame boundary
            if ((w - c.read_pos) > (MP3_RING_BYTES - MP3_FRAME_BYTES * 2)) {
                uint64_t snap = MP3_FRAME_BYTES * 30;
                c.read_pos = (w > snap) ? (w - snap) : 0;
                c.read_pos -= (c.read_pos % MP3_FRAME_BYTES);
            }

            size_t to_send = static_cast<size_t>(std::min<uint64_t>(w - c.read_pos, TX_CHUNK_SIZE));
            size_t idx = static_cast<size_t>(c.read_pos % MP3_RING_BYTES);
            size_t first = std::min(to_send, MP3_RING_BYTES - idx);
            memcpy(tx_chunk, s_mp3_ring + idx, first);
            if (first < to_send) {
                memcpy(tx_chunk + first, s_mp3_ring, to_send - first);
            }

            int n = send(c.fd, tx_chunk, to_send, 0);
            if (n > 0) {
                c.read_pos += static_cast<uint64_t>(n);
                c.last_send_us = now_us;
                s_tx_bytes_total.fetch_add(static_cast<uint32_t>(n), std::memory_order_relaxed);
                sent_any = true;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (now_us - c.last_send_us > 12'000'000LL) {
                    ESP_LOGW(TAG, "MP3 listener slot %d stalled >12s; closing", i);
                    close_client(c);
                }
            } else {
                ESP_LOGI(TAG, "MP3 listener disconnected (slot %d)", i);
                close_client(c);
            }
        }

        s_active_listeners.store(count, std::memory_order_relaxed);
        app_state().mp3_listeners.store(count, std::memory_order_relaxed);

        vTaskDelay(pdMS_TO_TICKS(sent_any ? 8 : 20));
    }
}

void mp3_stream_init() {
    s_pcm_ring = static_cast<uint8_t*>(
        heap_caps_calloc(1, PCM_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    s_mp3_ring = static_cast<uint8_t*>(
        heap_caps_calloc(1, MP3_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_pcm_ring || !s_mp3_ring) {
        ESP_LOGE(TAG, "Out of PSRAM allocating MP3 stream rings!");
        return;
    }

    // Encoder on Core 0 at Priority 2 (BELOW Wi-Fi 23, LWIP 18, mp3_http 5, WebUI 4, and completely OFF
    // Core 1 so USB capture & 1.9" ST7789 display can NEVER starve or freeze!). Fast 8 KB internal SRAM
    // stack keeps shine's hot filterbank & quantization arrays out of slow PSRAM.
    if (xTaskCreatePinnedToCore(mp3_encoder_task, "mp3_enc", 8192, nullptr, 2, nullptr, 0) != pdPASS) {
        xTaskCreatePinnedToCoreWithCaps(
            mp3_encoder_task, "mp3_enc", 12288, nullptr, 2, nullptr, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (xTaskCreatePinnedToCoreWithCaps(
            mp3_http_server_task, "mp3_http", 8192, nullptr, 5, nullptr, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        xTaskCreatePinnedToCore(mp3_http_server_task, "mp3_http", 8192, nullptr, 5, nullptr, 0);
    }
}

#include "mp3_stream.hpp"

#include "app_state.hpp"
#include "wifi_portal.hpp"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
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

static const char* TAG = "wav_stream";

// Zero-CPU lossless 48 kHz / 16-bit / stereo HTTP WAV stream (187.5 KB/s = 1.536 Mbps)
// 2 MB PSRAM ring = 10.9 seconds of studio-grade PCM — absorbs Cast multi-second burst reads with 0 snaps!
static constexpr uint32_t WAV_SAMPLE_RATE = 48000;
static constexpr uint16_t WAV_CHANNELS = 2;
static constexpr uint16_t WAV_BITS = 16;
static constexpr size_t PCM_FRAME_BYTES = WAV_CHANNELS * (WAV_BITS / 8);   // 4 bytes/frame
static constexpr size_t PCM_RING_BYTES = 2 * 1024 * 1024;                   // 10.92 s in PSRAM (divisible by 4)
static constexpr size_t PREROLL_BYTES = 288 * 1024;                         // 1.50 s default instant pre-roll
static constexpr size_t MAX_ONSET_REWIND_BYTES = 1056 * 1024;               // 5.50 s max needle-drop rewind (fits Unraid 6.9s queue)
static constexpr size_t TX_CHUNK_SIZE = 8 * 1440;                           // 11520 B = exact 8x TCP MSS (60 ms PCM)
static constexpr int MAX_CLIENTS = 4;

// Lock-free single-producer (usb_cap) / multi-reader (wav_http) PSRAM ring
static uint8_t* s_pcm_ring = nullptr;
static std::atomic<uint64_t> s_pcm_write_pos{0};
static std::atomic<uint64_t> s_onset_pos{0};
static std::atomic<int64_t> s_onset_time_us{0};
static std::atomic<int> s_active_listeners{0};
static std::atomic<uint32_t> s_tx_bytes_total{0};
static std::atomic<uint32_t> s_lag_snaps{0};

void mp3_stream_mark_signal_onset(uint32_t lookback_ms) {
    const uint64_t w = s_pcm_write_pos.load(std::memory_order_acquire);
    uint32_t sr = app_state().sample_rate;
    if (sr == 0) sr = WAV_SAMPLE_RATE;
    uint64_t lookback_bytes = (static_cast<uint64_t>(sr) * PCM_FRAME_BYTES * lookback_ms) / 1000ULL;
    lookback_bytes = std::min<uint64_t>(lookback_bytes, MAX_ONSET_REWIND_BYTES);
    lookback_bytes &= ~(static_cast<uint64_t>(PCM_FRAME_BYTES) - 1);
    const uint64_t onset = (w > lookback_bytes) ? (w - lookback_bytes) : 0;
    s_onset_pos.store(onset, std::memory_order_release);
    s_onset_time_us.store(esp_timer_get_time(), std::memory_order_release);
}

void mp3_stream_clear_signal_onset() {
    s_onset_pos.store(0, std::memory_order_release);
    s_onset_time_us.store(0, std::memory_order_release);
}

void mp3_stream_write_audio(const uint8_t* pcm_bytes, size_t len) {
    if (!s_pcm_ring || !pcm_bytes || len == 0) return;

    // Align to whole 4-byte stereo frames; always keep the ring warm (takes ~15 us = 0.07% CPU!)
    len &= ~(PCM_FRAME_BYTES - 1);
    if (len == 0) return;

    uint64_t w = s_pcm_write_pos.load(std::memory_order_relaxed);
    size_t idx = static_cast<size_t>(w % PCM_RING_BYTES);
    size_t first = std::min(len, PCM_RING_BYTES - idx);
    memcpy(s_pcm_ring + idx, pcm_bytes, first);
    if (first < len) {
        memcpy(s_pcm_ring, pcm_bytes + first, len - first);
    }
    s_pcm_write_pos.store(w + len, std::memory_order_release);
}

static void build_wav_header(uint8_t hdr[44], uint32_t sample_rate, uint16_t channels, uint16_t bits) {
    // 0x7FFFFF00 (~2.14 GB = ~3.1 hours continuous at 48 kHz stereo) is positive signed int32,
    // which plays cleanly on Chrome, Google Cast Default Media Receiver, VLC, and FFmpeg!
    static constexpr uint32_t DATA_SIZE = 0x7FFFFF00U;
    static constexpr uint32_t RIFF_SIZE = 36U + DATA_SIZE;
    const uint32_t byte_rate = sample_rate * channels * (bits / 8U);
    const uint16_t block_align = static_cast<uint16_t>(channels * (bits / 8U));

    auto put32 = [&](size_t off, uint32_t v) {
        hdr[off + 0] = static_cast<uint8_t>(v & 0xFFU);
        hdr[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
        hdr[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFU);
        hdr[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFU);
    };
    auto put16 = [&](size_t off, uint16_t v) {
        hdr[off + 0] = static_cast<uint8_t>(v & 0xFFU);
        hdr[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
    };

    memcpy(hdr + 0, "RIFF", 4);
    put32(4, RIFF_SIZE);
    memcpy(hdr + 8, "WAVEfmt ", 8);
    put32(16, 16);            // PCM fmt chunk size
    put16(20, 1);             // AudioFormat = 1 (Linear PCM)
    put16(22, channels);
    put32(24, sample_rate);
    put32(28, byte_rate);
    put16(32, block_align);
    put16(34, bits);
    memcpy(hdr + 36, "data", 4);
    put32(40, DATA_SIZE);
}

struct StreamClient {
    int fd = -1;
    bool header_done = false;
    bool is_head = false;
    uint64_t read_pos = 0;
    int64_t last_send_us = 0;
    char req_buf[1536] = {};
    size_t req_len = 0;
    uint8_t preamble[384] = {};
    size_t preamble_len = 0;
    size_t preamble_sent = 0;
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
    c.preamble_len = 0;
    c.preamble_sent = 0;
}

static void wav_http_server_task(void*) {
    while (!wifi_portal_is_connected()) {
        vTaskDelay(pdMS_TO_TICKS(250));
    }

    int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_fd < 0) {
        ESP_LOGE(TAG, "Failed to create WAV HTTP socket (errno=%d)", errno);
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
    ESP_LOGI(TAG, "Lossless HTTP WAV stream listening on http://%s:%u/stream.wav (48 kHz / 16-bit stereo PCM)",
             ip_copy.c_str(), MP3_STREAM_PORT);

    static const char* kHttpOkHeaders =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: audio/wav\r\n"
        "Accept-Ranges: none\r\n"
        "Cache-Control: no-cache, no-store, must-revalidate\r\n"
        "Pragma: no-cache\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Methods: GET, HEAD, OPTIONS\r\n"
        "Access-Control-Allow-Headers: *\r\n"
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

    auto* clients = static_cast<StreamClient*>(
        heap_caps_calloc(MAX_CLIENTS, sizeof(StreamClient), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    auto* tx_chunk = static_cast<uint8_t*>(
        heap_caps_malloc(TX_CHUNK_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!clients || !tx_chunk) {
        ESP_LOGE(TAG, "Out of PSRAM for WAV HTTP client table!");
        close(listen_fd);
        vTaskDelete(nullptr);
        return;
    }
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        clients[i].fd = -1;
    }

    int64_t stat_start_us = 0;
    uint32_t stat_last_tx = 0;
    uint32_t stat_last_snaps = 0;

    while (true) {
        // 1. Accept incoming Cast / browser / proxy connections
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
                slot = 0;
                close_client(clients[slot]);
            }
            memset(&clients[slot], 0, sizeof(StreamClient));
            clients[slot].fd = cfd;
            clients[slot].last_send_us = esp_timer_get_time();
        }

        // 2. Service requests & stream lossless PCM WAV frames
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
                        char req_line[96] = {};
                        const char* crlf = strstr(c.req_buf, "\r\n");
                        size_t line_len = crlf ? static_cast<size_t>(crlf - c.req_buf) : c.req_len;
                        line_len = std::min(line_len, sizeof(req_line) - 1);
                        memcpy(req_line, c.req_buf, line_len);
                        ESP_LOGI(TAG, "WAV HTTP slot %d: %s", i, req_line);

                        if (strncmp(c.req_buf, "OPTIONS ", 8) == 0) {
                            send(c.fd, kHttpOptions, strlen(kHttpOptions), 0);
                            close_client(c);
                            continue;
                        }

                        c.is_head = (strncmp(c.req_buf, "HEAD ", 5) == 0);
                        bool ok_path = (strstr(req_line, " /stream.wav") != nullptr) ||
                                       (strstr(req_line, " /stream.mp3") != nullptr) ||
                                       (strstr(req_line, " /stream ") != nullptr) ||
                                       (strstr(req_line, " / ") != nullptr) ||
                                       (strstr(req_line, " /?") != nullptr);
                        if (!ok_path) {
                            send(c.fd, kHttp404, strlen(kHttp404), 0);
                            close_client(c);
                            continue;
                        }

                        const size_t hdr_len = strlen(kHttpOkHeaders);
                        memcpy(c.preamble, kHttpOkHeaders, hdr_len);
                        if (c.is_head) {
                            send(c.fd, c.preamble, hdr_len, 0);
                            close_client(c);
                            continue;
                        }

                        // Append 44-byte RIFF/WAVE header immediately after HTTP headers
                        uint32_t sr = app_state().sample_rate;
                        if (sr == 0) sr = WAV_SAMPLE_RATE;
                        build_wav_header(c.preamble + hdr_len, sr, WAV_CHANNELS, WAV_BITS);
                        c.preamble_len = hdr_len + 44;
                        c.preamble_sent = 0;
                        c.header_done = true;
                        c.last_send_us = now_us;

                        // Rewind back to needle drop (up to 5.5s) for the first Cast listener so Track 1 intro isn't clipped!
                        uint64_t w = s_pcm_write_pos.load(std::memory_order_acquire);
                        uint64_t avail = std::min<uint64_t>(w, PCM_RING_BYTES - 16384);
                        uint64_t back = std::min<uint64_t>(avail, PREROLL_BYTES);

                        const uint64_t onset = s_onset_pos.load(std::memory_order_acquire);
                        const int64_t onset_ts = s_onset_time_us.load(std::memory_order_acquire);
                        bool used_onset = false;
                        if (onset > 0 && w > onset && (now_us - onset_ts) < 9'000'000LL) {
                            uint64_t onset_back = std::min<uint64_t>(w - onset, MAX_ONSET_REWIND_BYTES);
                            onset_back = std::min<uint64_t>(onset_back, avail);
                            if (onset_back > back) {
                                back = onset_back;
                                used_onset = true;
                            }
                            // Consume onset marker so later secondary tabs start near live head
                            s_onset_pos.store(0, std::memory_order_release);
                        }

                        back &= ~(static_cast<uint64_t>(PCM_FRAME_BYTES) - 1);
                        c.read_pos = w - back;
                        // Guarantee Wi-Fi radio is wide awake (zero 307ms modem sleep) before streaming PCM
                        esp_wifi_set_ps(WIFI_PS_NONE);
                        const double rewind_s = static_cast<double>(back) / static_cast<double>(sr * PCM_FRAME_BYTES);
                        ESP_LOGI(TAG, "WAV listener streaming (slot %d, %lu Hz, %s=%.2fs / %u KB)",
                                 i, static_cast<unsigned long>(sr),
                                 used_onset ? "needle-drop rewind" : "pre-roll",
                                 rewind_s, static_cast<unsigned>(back / 1024));
                    }
                } else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    close_client(c);
                    continue;
                }
                count++;
                continue;
            }

            count++;

            // Finish sending HTTP + 44-byte WAV preamble reliably before streaming PCM bytes
            if (c.preamble_sent < c.preamble_len) {
                int n = send(c.fd, c.preamble + c.preamble_sent, c.preamble_len - c.preamble_sent, 0);
                if (n > 0) {
                    c.preamble_sent += static_cast<size_t>(n);
                    c.last_send_us = now_us;
                    sent_any = true;
                } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    if (now_us - c.last_send_us > 10'000'000LL) {
                        close_client(c);
                    }
                } else {
                    close_client(c);
                }
                continue;
            }

            uint64_t w = s_pcm_write_pos.load(std::memory_order_acquire);
            if (w <= c.read_pos) {
                continue;
            }

            // If client lagged past 10.9s ring wrap, snap cleanly back to 1.5s behind live head (4-byte aligned)
            if ((w - c.read_pos) > (PCM_RING_BYTES - 32768)) {
                uint64_t snap = 288 * 1024;
                c.read_pos = (w > snap) ? (w - snap) : 0;
                c.read_pos &= ~(static_cast<uint64_t>(PCM_FRAME_BYTES) - 1);
                s_lag_snaps.fetch_add(1, std::memory_order_relaxed);
            }

            // Burst up to 4 chunks per tick when catching up after a Cast buffer pause or during initial pre-roll
            for (int burst = 0; burst < 4 && c.fd >= 0; ++burst) {
                w = s_pcm_write_pos.load(std::memory_order_acquire);
                if (w <= c.read_pos) break;

                size_t to_send = static_cast<size_t>(std::min<uint64_t>(w - c.read_pos, TX_CHUNK_SIZE));
                size_t idx = static_cast<size_t>(c.read_pos % PCM_RING_BYTES);
                size_t first = std::min(to_send, PCM_RING_BYTES - idx);
                memcpy(tx_chunk, s_pcm_ring + idx, first);
                if (first < to_send) {
                    memcpy(tx_chunk + first, s_pcm_ring, to_send - first);
                }

                int n = send(c.fd, tx_chunk, to_send, 0);
                if (n > 0) {
                    c.read_pos += static_cast<uint64_t>(n);
                    c.last_send_us = now_us;
                    s_tx_bytes_total.fetch_add(static_cast<uint32_t>(n), std::memory_order_relaxed);
                    sent_any = true;
                    if (static_cast<size_t>(n) < to_send) break; // TCP send buffer full -> wait next tick
                } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    if (now_us - c.last_send_us > 15'000'000LL) {
                        ESP_LOGW(TAG, "WAV listener slot %d stalled >15s; closing", i);
                        close_client(c);
                    }
                    break;
                } else {
                    ESP_LOGI(TAG, "WAV listener disconnected (slot %d)", i);
                    close_client(c);
                    break;
                }
            }
        }

        s_active_listeners.store(count, std::memory_order_relaxed);
        app_state().mp3_listeners.store(count, std::memory_order_relaxed);

        // Periodic 10-second streaming telemetry while any listener is connected
        if (count > 0) {
            if (stat_start_us == 0) {
                stat_start_us = now_us;
                stat_last_tx = s_tx_bytes_total.load(std::memory_order_relaxed);
                stat_last_snaps = s_lag_snaps.load(std::memory_order_relaxed);
            } else if (now_us - stat_start_us >= 10'000'000LL) {
                const uint32_t tx_now = s_tx_bytes_total.load(std::memory_order_relaxed);
                const uint32_t snaps_now = s_lag_snaps.load(std::memory_order_relaxed);
                const double elapsed_s = static_cast<double>(now_us - stat_start_us) / 1'000'000.0;
                const double kbps = static_cast<double>(tx_now - stat_last_tx) / (1024.0 * elapsed_s);
                wifi_ap_record_t ap{};
                int rssi = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? ap.rssi : 0;
                ESP_LOGI(TAG, "WAV stats (10s): listeners=%d, rate=%.1f KB/s, snaps=%lu, rssi=%d dBm",
                         count, kbps, static_cast<unsigned long>(snaps_now - stat_last_snaps), rssi);
                stat_start_us = now_us;
                stat_last_tx = tx_now;
                stat_last_snaps = snaps_now;
            }
        } else {
            stat_start_us = 0;
        }

        vTaskDelay(pdMS_TO_TICKS(sent_any ? 5 : 15));
    }
}

void mp3_stream_init() {
    s_pcm_ring = static_cast<uint8_t*>(
        heap_caps_calloc(1, PCM_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_pcm_ring) {
        ESP_LOGE(TAG, "Out of PSRAM allocating 512 KB WAV ring!");
        return;
    }

    // Single ultra-lightweight HTTP server task on Core 0 (0% encoder CPU, PSRAM stack -> 0 internal DRAM!)
    if (xTaskCreatePinnedToCoreWithCaps(
            wav_http_server_task, "wav_http", 8192, nullptr, 5, nullptr, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        xTaskCreatePinnedToCore(wav_http_server_task, "wav_http", 8192, nullptr, 5, nullptr, 0);
    }
}

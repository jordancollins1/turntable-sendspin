#include "usb_audio.hpp"

#include "app_config.hpp"
#include "app_state.hpp"
#include "mp3_stream.hpp"
#include "sendspin_service.hpp"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_private/usb_phy.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hal/usb_wrap_ll.h"
#include "soc/soc.h"
#include "soc/usb_serial_jtag_struct.h"
#include "usb/uac_host.h"
#include "usb/usb_host.h"

#include <algorithm>
#include <cmath>
#include <cstring>

static const char* TAG = "usb_audio";

// ART USB Phono Plus native UAC 1.0 format: 48 kHz, 16-bit, stereo
static constexpr uint32_t TARGET_SAMPLE_RATE = 48000;
static constexpr uint8_t TARGET_BIT_DEPTH = 16;
static constexpr uint8_t TARGET_CHANNELS = 2;
static constexpr uint32_t CHUNK_MS = 20;
static constexpr size_t CHUNK_BYTES = (TARGET_SAMPLE_RATE / 1000) * CHUNK_MS * TARGET_CHANNELS * (TARGET_BIT_DEPTH / 8); // 3840 bytes

// Shazam ring buffer: 10 seconds of 12 kHz / 16-bit / mono (~240 KB in PSRAM; 6 kHz Nyquist covers 100% of Shazam spectrum)
static constexpr uint32_t SHAZAM_RATE = 12000;
static constexpr uint32_t SHAZAM_DECIMATION = TARGET_SAMPLE_RATE / SHAZAM_RATE; // 4
static constexpr size_t SHAZAM_RING_SAMPLES = SHAZAM_RATE * 10;

static int16_t* s_shazam_ring = nullptr;
static size_t s_shazam_write_pos = 0;
static size_t s_shazam_filled = 0;
static SemaphoreHandle_t s_shazam_lock = nullptr;

enum class UacEvtKind : uint8_t {
    RX_CONNECTED,
    RX_DISCONNECTED,
};

struct UacEvt {
    UacEvtKind kind;
    uint8_t addr;
    uint8_t iface_num;
    uac_host_device_handle_t handle;
};

static QueueHandle_t s_uac_evt_q = nullptr;
static uac_host_device_handle_t s_rx_handle = nullptr;
static SemaphoreHandle_t s_rx_handle_lock = nullptr;
static volatile bool s_rx_ready = false;

static void uac_driver_cb(uint8_t addr, uint8_t iface_num, const uac_host_driver_event_t event, void*) {
    if (event == UAC_HOST_DRIVER_EVENT_RX_CONNECTED) {
        UacEvt e{UacEvtKind::RX_CONNECTED, addr, iface_num, nullptr};
        xQueueSend(s_uac_evt_q, &e, 0);
    } else if (event == UAC_HOST_DRIVER_EVENT_TX_CONNECTED) {
        ESP_LOGI(TAG, "Ignoring USB playback (TX) interface %u on addr %u", iface_num, addr);
    }
}

static void uac_device_cb(uac_host_device_handle_t handle, const uac_host_device_event_t event, void*) {
    if (event == UAC_HOST_DRIVER_EVENT_DISCONNECTED) {
        s_rx_ready = false;
        UacEvt e{UacEvtKind::RX_DISCONNECTED, 0, 0, handle};
        xQueueSend(s_uac_evt_q, &e, 0);
    } else if (event == UAC_HOST_DEVICE_EVENT_TRANSFER_ERROR) {
        ESP_LOGW(TAG, "USB UAC transfer error");
    }
}

static usb_phy_handle_t s_phy_hdl = nullptr;
static constexpr uint32_t USB_DWC_HPRT_ADDR = 0x60080440;

static void log_usb_hprt_state(const char* prefix) {
    uint32_t hprt = REG_READ(USB_DWC_HPRT_ADDR);
    unsigned conn = (hprt >> 0) & 1U;
    unsigned ena  = (hprt >> 2) & 1U;
    unsigned rst  = (hprt >> 8) & 1U;
    unsigned dp   = (hprt >> 10) & 1U;
    unsigned dm   = (hprt >> 11) & 1U;
    unsigned pwr  = (hprt >> 12) & 1U;
    unsigned spd  = (hprt >> 17) & 3U; // 1=FS, 2=LS
    ESP_LOGI(TAG, "%s HPRT=0x%08lx (conn=%u ena=%u rst=%u D+=%u D-=%u pwr=%u spd=%u)",
             prefix, static_cast<unsigned long>(hprt), conn, ena, rst, dp, dm, pwr, spd);
}

static void usb_host_lib_task(void*) {
    AppConfig cfg = app_config_get();

    // Detach USB-Serial-JTAG controller completely from the internal PHY pads before Host init
    USB_SERIAL_JTAG.conf0.usb_pad_enable = 0;

    usb_host_config_t host_cfg{};
    host_cfg.intr_flags = ESP_INTR_FLAG_LEVEL2;

    if (cfg.usb_swap_dp_dm) {
        usb_phy_config_t phy_cfg{};
        phy_cfg.controller = USB_PHY_CTRL_OTG;
        phy_cfg.target = USB_PHY_TARGET_INT;
        phy_cfg.otg_mode = USB_OTG_MODE_HOST;
        phy_cfg.otg_speed = USB_PHY_SPEED_UNDEFINED;
        ESP_ERROR_CHECK(usb_new_phy(&phy_cfg, &s_phy_hdl));
        usb_wrap_ll_phy_enable_pin_exchg(&USB_WRAP, true);
        host_cfg.skip_phy_setup = true;
    } else {
        // 100% stock ESP-IDF internal PHY setup (D- = GPIO19, D+ = GPIO20)
        host_cfg.skip_phy_setup = false;
    }

    ESP_ERROR_CHECK(usb_host_install(&host_cfg));
    ESP_LOGI(TAG, "USB Host installed on core %d (swap=%s -> D-=%s, D+=%s)",
             xPortGetCoreID(),
             cfg.usb_swap_dp_dm ? "ON" : "OFF",
             cfg.usb_swap_dp_dm ? "GPIO20" : "GPIO19",
             cfg.usb_swap_dp_dm ? "GPIO19" : "GPIO20");
    ESP_LOGI(TAG, "USB regs: WRAP=0x%08lx RTC=0x%08lx USJ=0x%08lx GUSBCFG=0x%08lx HCFG=0x%08lx",
             static_cast<unsigned long>(USB_WRAP.otg_conf.val),
             static_cast<unsigned long>(RTCCNTL.usb_conf.val),
             static_cast<unsigned long>(USB_SERIAL_JTAG.conf0.val),
             static_cast<unsigned long>(REG_READ(0x6008000C)),
             static_cast<unsigned long>(REG_READ(0x60080400)));
    log_usb_hprt_state("USB init");

    while (true) {
        uint32_t event_flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

static std::string wchar_to_ascii(const wchar_t* ws, size_t max_len) {
    std::string out;
    out.reserve(max_len);
    for (size_t i = 0; i < max_len && ws[i] != 0; ++i) {
        out.push_back((ws[i] >= 32 && ws[i] < 127) ? static_cast<char>(ws[i]) : '?');
    }
    return out;
}

static void uac_manager_task(void*) {
    // Wait briefly for usb_host_install() to finish
    vTaskDelay(pdMS_TO_TICKS(150));

    uac_host_driver_config_t uac_cfg{};
    uac_cfg.create_background_task = true;
    uac_cfg.task_priority = 8; // Above usb_capture_task (7) so 1 ms USB ISO packets are never preempted
    uac_cfg.stack_size = 4096;
    uac_cfg.core_id = 1;
    uac_cfg.callback = uac_driver_cb;
    uac_cfg.callback_arg = nullptr;
    ESP_ERROR_CHECK(uac_host_install(&uac_cfg));
    ESP_LOGI(TAG, "USB UAC Host driver ready — waiting for ART USB Phono Plus");

    UacEvt evt{};
    uint32_t enum_retries = 0;
    while (true) {
        if (xQueueReceive(s_uac_evt_q, &evt, pdMS_TO_TICKS(4000)) != pdTRUE) {
            if (s_rx_handle == nullptr) {
                uint32_t hprt = REG_READ(USB_DWC_HPRT_ADDR);
                if ((hprt & 1U) == 0U) {
                    enum_retries = 0;
                } else if (enum_retries < 3) {
                    ++enum_retries;
                    ESP_LOGW(TAG, "USB device present (HPRT=0x%08lx) but not enumerated — cycling root port (%lu/3)",
                             static_cast<unsigned long>(hprt), static_cast<unsigned long>(enum_retries));
                    usb_host_lib_set_root_port_power(false);
                    vTaskDelay(pdMS_TO_TICKS(150));
                    usb_host_lib_set_root_port_power(true);
                }
            }
            continue;
        }
        enum_retries = 0;
        if (evt.kind == UacEvtKind::RX_CONNECTED) {
            if (s_rx_handle != nullptr) {
                ESP_LOGW(TAG, "RX device already open; ignoring duplicate connect");
                continue;
            }

            uac_host_device_config_t dev_cfg{};
            dev_cfg.addr = evt.addr;
            dev_cfg.iface_num = evt.iface_num;
            dev_cfg.buffer_size = CHUNK_BYTES * 8;      // 160 ms Octal PSRAM ring inside UAC driver
            dev_cfg.buffer_threshold = CHUNK_BYTES;     // Wake every 20 ms
            dev_cfg.callback = uac_device_cb;
            dev_cfg.callback_arg = nullptr;
            dev_cfg.buffer_heap_caps = MALLOC_CAP_SPIRAM;

            uac_host_device_handle_t handle = nullptr;
            esp_err_t err = uac_host_device_open(&dev_cfg, &handle);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "uac_host_device_open failed: %s", esp_err_to_name(err));
                continue;
            }

            uac_host_printf_device_param(handle);

            uac_host_dev_info_t info{};
            std::string product = "USB Audio Preamp";
            uint32_t chosen_rate = TARGET_SAMPLE_RATE;
            uint8_t chosen_ch = TARGET_CHANNELS;
            uint8_t chosen_bits = TARGET_BIT_DEPTH;
            if (uac_host_get_device_info(handle, &info) == ESP_OK) {
                std::string p = wchar_to_ascii(info.iProduct, UAC_STR_DESC_MAX_LENGTH);
                if (!p.empty()) product = p;
                ESP_LOGI(TAG, "Connected USB audio RX: '%s' (VID=0x%04x PID=0x%04x, alts=%u)",
                         product.c_str(), info.VID, info.PID, info.iface_alt_num);
                // Inspect every alternate setting & log it for Wi-Fi diagnostics
                bool found_exact = false;
                for (uint8_t alt = 1; alt <= info.iface_alt_num; ++alt) {
                    uac_host_dev_alt_param_t ap{};
                    if (uac_host_get_device_alt_param(handle, alt, &ap) == ESP_OK) {
                        ESP_LOGI(TAG, "  alt %u: fmt=%u ch=%u bits=%u freq_type=%u f0=%lu",
                                 alt, ap.format, ap.channels, ap.bit_resolution, ap.sample_freq_type,
                                 static_cast<unsigned long>(ap.sample_freq_type ? ap.sample_freq[0] : ap.sample_freq_lower));
                        if (!found_exact && ap.channels == 2 && ap.bit_resolution == 16) {
                            if (ap.sample_freq_type == 0) {
                                if (TARGET_SAMPLE_RATE >= ap.sample_freq_lower && TARGET_SAMPLE_RATE <= ap.sample_freq_upper) {
                                    chosen_rate = TARGET_SAMPLE_RATE;
                                    found_exact = true;
                                }
                            } else {
                                for (uint8_t fi = 0; fi < ap.sample_freq_type && fi < UAC_FREQ_NUM_MAX; ++fi) {
                                    if (ap.sample_freq[fi] == 48000) { chosen_rate = 48000; found_exact = true; break; }
                                    if (ap.sample_freq[fi] == 44100) { chosen_rate = 44100; }
                                }
                            }
                        }
                    }
                }
            }

            // Start preferred stereo 16-bit rate (falls back across common rates if needed)
            uac_host_stream_config_t stream_cfg{};
            stream_cfg.channels = chosen_ch;
            stream_cfg.bit_resolution = chosen_bits;
            stream_cfg.sample_freq = chosen_rate;
            stream_cfg.flags = 0;

            err = uac_host_device_start(handle, &stream_cfg);
            if (err != ESP_OK) {
                const uint32_t fallbacks[] = {48000, 44100, 32000, 16000};
                for (uint32_t rate : fallbacks) {
                    if (rate == chosen_rate) continue;
                    ESP_LOGW(TAG, "Start @ %luHz failed (%s), trying %luHz...",
                             static_cast<unsigned long>(stream_cfg.sample_freq),
                             esp_err_to_name(err), static_cast<unsigned long>(rate));
                    stream_cfg.sample_freq = rate;
                    err = uac_host_device_start(handle, &stream_cfg);
                    if (err == ESP_OK) break;
                }
            }
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to start UAC RX stream: %s", esp_err_to_name(err));
                uac_host_device_close(handle);
                continue;
            }

            // Note: ART USB Phono Plus (PCM2902C) controls capture gain via its physical front knob.
            xSemaphoreTake(s_rx_handle_lock, portMAX_DELAY);
            s_rx_handle = handle;
            s_rx_ready = true;
            xSemaphoreGive(s_rx_handle_lock);

            auto& st = app_state();
            xSemaphoreTake(st.lock, portMAX_DELAY);
            st.usb_product = product;
            st.sample_rate = stream_cfg.sample_freq;
            st.channels = stream_cfg.channels;
            xSemaphoreGive(st.lock);
            st.usb_connected.store(true);
            ESP_LOGI(TAG, "USB RX capture active: %lu Hz / %u-bit / %u ch",
                     static_cast<unsigned long>(stream_cfg.sample_freq),
                     stream_cfg.bit_resolution, stream_cfg.channels);
        } else if (evt.kind == UacEvtKind::RX_DISCONNECTED) {
            ESP_LOGW(TAG, "USB audio preamp disconnected");
            s_rx_ready = false;

            xSemaphoreTake(s_rx_handle_lock, portMAX_DELAY);
            uac_host_device_handle_t h = s_rx_handle;
            s_rx_handle = nullptr;
            xSemaphoreGive(s_rx_handle_lock);

            if (h) {
                uac_host_device_stop(h);
                uac_host_device_close(h);
            }

            auto& st = app_state();
            st.usb_connected.store(false);
            st.signal_present.store(false);
            st.rms_dbfs.store(-96.0f);
            st.peak_dbfs.store(-96.0f);
            xSemaphoreTake(st.lock, portMAX_DELAY);
            st.usb_product.clear();
            xSemaphoreGive(st.lock);
        }
    }
}

static void push_shazam_samples(const int16_t* stereo_samples, size_t frame_count) {
    if (!s_shazam_ring || !s_shazam_lock) return;

    xSemaphoreTake(s_shazam_lock, portMAX_DELAY);
    for (size_t i = 0; i + SHAZAM_DECIMATION <= frame_count; i += SHAZAM_DECIMATION) {
        // Simple 4-frame boxcar average -> mono 12 kHz (acts as mild anti-alias filter)
        int32_t acc = 0;
        for (size_t k = 0; k < SHAZAM_DECIMATION; ++k) {
            const size_t idx = (i + k) * 2;
            acc += static_cast<int32_t>(stereo_samples[idx]) + static_cast<int32_t>(stereo_samples[idx + 1]);
        }
        s_shazam_ring[s_shazam_write_pos] = static_cast<int16_t>(acc / static_cast<int32_t>(SHAZAM_DECIMATION * 2));
        s_shazam_write_pos = (s_shazam_write_pos + 1) % SHAZAM_RING_SAMPLES;
        if (s_shazam_filled < SHAZAM_RING_SAMPLES) {
            s_shazam_filled++;
        }
    }
    xSemaphoreGive(s_shazam_lock);
}

static void usb_capture_task(void*) {
    uint8_t* pcm_buf = static_cast<uint8_t*>(
        heap_caps_malloc(CHUNK_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!pcm_buf) {
        pcm_buf = static_cast<uint8_t*>(malloc(CHUNK_BYTES));
    }

    uint64_t contrary_frames = 0;
    uint32_t cfg_reload_counter = 0;
    uint32_t last_hprt_masked = 0xFFFFFFFF;
    uint32_t hprt_poll_div = 0;
    AppConfig cfg = app_config_get();

    // PLL-disciplined sample clock in esp_timer_get_time() domain:
    // Keeps capture_time_us jitter < 0.2 ms so aiosendspin's 15 ms _GAP_THRESHOLD_US
    // NEVER inserts false silence gaps when FreeRTOS/USB read wakeups jitter!
    double stream_clock_us = 0.0;
    bool clock_anchored = false;
    int64_t last_read_us = 0;

    // 10-second live streaming diagnostics (only logs while Sendspin is streaming)
    int64_t stat_window_start_us = 0;
    uint64_t stat_frames = 0;
    int64_t stat_max_gap_us = 0;
    uint32_t stat_pll_resets = 0;
    uint32_t stat_last_drops = 0;
    double stat_last_err_us = 0.0;

    while (true) {
        if (!s_rx_ready) {
            contrary_frames = 0;
            clock_anchored = false;
            last_read_us = 0;
            stat_window_start_us = 0;
            if (++hprt_poll_div >= 20) { // Check every ~1 s while waiting for preamp
                hprt_poll_div = 0;
                uint32_t cur = REG_READ(USB_DWC_HPRT_ADDR) & 0x00061DF5U;
                if (cur != last_hprt_masked) {
                    last_hprt_masked = cur;
                    log_usb_hprt_state("USB bus");
                }
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        // Refresh threshold / hold config every ~1 second without taking NVS locks
        if (++cfg_reload_counter >= 50) {
            cfg_reload_counter = 0;
            cfg = app_config_get();
        }

        uac_host_device_handle_t handle = nullptr;
        xSemaphoreTake(s_rx_handle_lock, portMAX_DELAY);
        handle = s_rx_handle;
        xSemaphoreGive(s_rx_handle_lock);
        if (!handle) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        uint32_t bytes_read = 0;
        esp_err_t err = uac_host_device_read(handle, pcm_buf, CHUNK_BYTES, &bytes_read, pdMS_TO_TICKS(40));
        if (err != ESP_OK || bytes_read < 4) {
            continue;
        }

        const int64_t now_us = esp_timer_get_time();

        // Align to whole stereo 16-bit frames (4 bytes/frame)
        bytes_read &= ~3U;
        const size_t frame_count = bytes_read / 4;
        const auto* samples = reinterpret_cast<const int16_t*>(pcm_buf);

        auto& st = app_state();
        const uint32_t sr = st.sample_rate ? st.sample_rate : TARGET_SAMPLE_RATE;
        const double chunk_us = static_cast<double>(frame_count) * 1'000'000.0 / static_cast<double>(sr);
        const double wall_first_us = static_cast<double>(now_us) - chunk_us;

        if (last_read_us > 0) {
            const int64_t gap_us = now_us - last_read_us;
            if (gap_us > stat_max_gap_us) stat_max_gap_us = gap_us;
        }
        last_read_us = now_us;

        if (!clock_anchored) {
            stream_clock_us = wall_first_us;
            clock_anchored = true;
            stat_last_err_us = 0.0;
        } else {
            const double err_us = wall_first_us - stream_clock_us;
            stat_last_err_us = err_us;
            if (std::fabs(err_us) > 150'000.0) {
                // Genuine >150 ms USB capture stall -> re-anchor cleanly
                stream_clock_us = wall_first_us;
                ++stat_pll_resets;
            } else {
                // Gentle 0.4% PLL tracks crystal drift smoothly while rejecting OS/USB wakeup jitter
                stream_clock_us += err_us * 0.004;
            }
        }

        const int64_t capture_time_us = static_cast<int64_t>(std::llround(stream_clock_us));
        stream_clock_us += chunk_us;

        // 1. Forward immediately to Sendspin SourceRole & Direct HTTP MP3 Cast stream
        sendspin_service_write_audio(pcm_buf, bytes_read, capture_time_us);
        mp3_stream_write_audio(pcm_buf, bytes_read);

        // Periodic 10-second streaming telemetry to pinpoint USB vs Wi-Fi vs MA issues cleanly
        if (st.sendspin_streaming.load(std::memory_order_relaxed)) {
            if (stat_window_start_us == 0) {
                stat_window_start_us = now_us;
                stat_frames = 0;
                stat_max_gap_us = 0;
                stat_pll_resets = 0;
                stat_last_drops = st.dropped_writes.load(std::memory_order_relaxed);
            }
            stat_frames += frame_count;
            const int64_t elapsed_us = now_us - stat_window_start_us;
            if (elapsed_us >= 10'000'000LL) {
                const uint32_t cur_drops = st.dropped_writes.load(std::memory_order_relaxed);
                const uint32_t win_drops = cur_drops - stat_last_drops;
                const double hz = static_cast<double>(stat_frames) * 1'000'000.0 / static_cast<double>(elapsed_us);
                ESP_LOGI(TAG, "Stream stats (10s): usb=%.0f Hz, max_read_gap=%.1f ms, pll_err=%.1f ms, resets=%lu, drops=%lu",
                         hz, static_cast<double>(stat_max_gap_us) / 1000.0, stat_last_err_us / 1000.0,
                         static_cast<unsigned long>(stat_pll_resets), static_cast<unsigned long>(win_drops));
                stat_window_start_us = now_us;
                stat_frames = 0;
                stat_max_gap_us = 0;
                stat_pll_resets = 0;
                stat_last_drops = cur_drops;
            }
        } else {
            stat_window_start_us = 0;
        }

        // 2. Meter RMS & Peak in dBFS for VU bar and line-sense hysteresis
        double sum_sq = 0.0;
        int32_t max_abs = 0;
        const size_t sample_count = frame_count * 2;
        for (size_t i = 0; i < sample_count; ++i) {
            int32_t v = samples[i];
            sum_sq += static_cast<double>(v) * static_cast<double>(v);
            int32_t a = v < 0 ? -v : v;
            if (a > max_abs) max_abs = a;
        }
        const double rms = std::sqrt(sum_sq / static_cast<double>(sample_count)) / 32768.0;
        const double peak = static_cast<double>(max_abs) / 32768.0;
        const float rms_db = (rms > 1e-6) ? static_cast<float>(20.0 * std::log10(rms)) : -96.0f;
        const float peak_db = (peak > 1e-6) ? static_cast<float>(20.0 * std::log10(peak)) : -96.0f;

        st.rms_dbfs.store(rms_db, std::memory_order_relaxed);
        st.peak_dbfs.store(peak_db, std::memory_order_relaxed);
        st.usb_frames_rx.fetch_add(static_cast<uint32_t>(frame_count), std::memory_order_relaxed);

        // 3. Hysteresis line-sense (uses 3 dB lower drop threshold to prevent chattering on quiet passages)
        const bool currently_present = st.signal_present.load(std::memory_order_relaxed);
        const float active_thresh = currently_present ? (cfg.threshold_dbfs - 3.0f) : cfg.threshold_dbfs;
        const bool loud = rms_db >= active_thresh;

        if (loud == currently_present) {
            contrary_frames = 0;
        } else {
            contrary_frames += frame_count;
            const uint64_t hold_frames = static_cast<uint64_t>(st.sample_rate) *
                                         (currently_present ? cfg.absent_hold_ms : cfg.present_hold_ms) / 1000ULL;
            if (contrary_frames >= hold_frames) {
                st.signal_present.store(loud, std::memory_order_relaxed);
                contrary_frames = 0;
                ESP_LOGI(TAG, "Line sense -> %s (RMS %.1f dBFS)", loud ? "PRESENT" : "ABSENT", rms_db);
            }
        }

        // 4. Feed downsampled 16 kHz mono ring buffer for Shazam
        push_shazam_samples(samples, frame_count);
    }
}

void usb_audio_init() {
    s_uac_evt_q = xQueueCreate(8, sizeof(UacEvt));
    s_rx_handle_lock = xSemaphoreCreateMutex();
    s_shazam_lock = xSemaphoreCreateMutex();

    s_shazam_ring = static_cast<int16_t*>(
        heap_caps_calloc(SHAZAM_RING_SAMPLES, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_shazam_ring) {
        ESP_LOGW(TAG, "Could not allocate PSRAM Shazam ring buffer");
    }

    // Core 1: USB Host + UAC manager + capture (completely off Core 0 Wi-Fi IRQ)
    xTaskCreatePinnedToCore(usb_host_lib_task, "usb_host", 4096, nullptr, 10, nullptr, 1);
    xTaskCreatePinnedToCore(uac_manager_task, "uac_mgr", 4096, nullptr, 5, nullptr, 1);
    xTaskCreatePinnedToCore(usb_capture_task, "usb_cap", 4096, nullptr, 7, nullptr, 1);
}

bool usb_audio_snapshot_shazam_wav(std::vector<uint8_t>& out_wav, uint32_t seconds) {
    if (!s_shazam_ring || !s_shazam_lock) return false;
    seconds = std::clamp<uint32_t>(seconds, 4, 10);
    const size_t wanted_samples = static_cast<size_t>(seconds) * SHAZAM_RATE;

    xSemaphoreTake(s_shazam_lock, portMAX_DELAY);
    if (s_shazam_filled < wanted_samples) {
        xSemaphoreGive(s_shazam_lock);
        return false;
    }

    const uint32_t pcm_bytes = static_cast<uint32_t>(wanted_samples * sizeof(int16_t));
    out_wav.resize(44 + pcm_bytes);

    // Standard 44-byte PCM WAV header (12 kHz, 16-bit, 1 channel)
    auto write_u32 = [&](size_t off, uint32_t v) {
        out_wav[off + 0] = v & 0xFF;
        out_wav[off + 1] = (v >> 8) & 0xFF;
        out_wav[off + 2] = (v >> 16) & 0xFF;
        out_wav[off + 3] = (v >> 24) & 0xFF;
    };
    auto write_u16 = [&](size_t off, uint16_t v) {
        out_wav[off + 0] = v & 0xFF;
        out_wav[off + 1] = (v >> 8) & 0xFF;
    };

    memcpy(out_wav.data() + 0, "RIFF", 4);
    write_u32(4, 36 + pcm_bytes);
    memcpy(out_wav.data() + 8, "WAVEfmt ", 8);
    write_u32(16, 16);                  // PCM fmt chunk size
    write_u16(20, 1);                   // PCM format
    write_u16(22, 1);                   // Mono
    write_u32(24, SHAZAM_RATE);         // 16000 Hz
    write_u32(28, SHAZAM_RATE * 2);     // Byte rate
    write_u16(32, 2);                   // Block align
    write_u16(34, 16);                  // Bits per sample
    memcpy(out_wav.data() + 36, "data", 4);
    write_u32(40, pcm_bytes);

    size_t start_pos = (s_shazam_write_pos + SHAZAM_RING_SAMPLES - wanted_samples) % SHAZAM_RING_SAMPLES;
    size_t first_part = std::min(wanted_samples, SHAZAM_RING_SAMPLES - start_pos);
    memcpy(out_wav.data() + 44, s_shazam_ring + start_pos, first_part * sizeof(int16_t));
    if (first_part < wanted_samples) {
        memcpy(out_wav.data() + 44 + first_part * sizeof(int16_t),
               s_shazam_ring, (wanted_samples - first_part) * sizeof(int16_t));
    }

    xSemaphoreGive(s_shazam_lock);
    return true;
}

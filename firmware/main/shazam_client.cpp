#include "shazam_client.hpp"

#include "app_config.hpp"
#include "app_state.hpp"
#include "usb_audio.hpp"
#include "wifi_portal.hpp"

#include <ArduinoJson.h>
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "jpeg_decoder.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <vector>

static const char* TAG = "shazam_cli";
static std::atomic<bool> s_trigger_now{false};
static std::string s_last_art_url;

struct HttpBuf {
    std::vector<uint8_t>* data;
    size_t max_bytes;
};

static esp_err_t http_collect_cb(esp_http_client_event_t* evt) {
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->user_data && evt->data && evt->data_len > 0) {
        auto* hb = static_cast<HttpBuf*>(evt->user_data);
        if (hb->data->size() + evt->data_len <= hb->max_bytes) {
            const auto* p = static_cast<const uint8_t*>(evt->data);
            hb->data->insert(hb->data->end(), p, p + evt->data_len);
        }
        // Gentle yield between art chunks so 2.4 GHz RX never crowds out outgoing WAV Cast TX
        vTaskDelay(pdMS_TO_TICKS(4));
    }
    return ESP_OK;
}

static std::string trim_slash(std::string url) {
    while (!url.empty() && url.back() == '/') {
        url.pop_back();
    }
    return url;
}

// Optional direct Home Assistant trigger when needle drops / stops
static void fire_ha_trigger(const AppConfig& cfg, bool playing) {
    if (cfg.ha_url.empty()) return;
    std::string base = trim_slash(cfg.ha_url);

    std::string url;
    std::string body;
    bool use_auth = false;

    if (!cfg.ha_webhook_id.empty()) {
        url = base + "/api/webhook/" + cfg.ha_webhook_id;
        body = std::string(R"({"state":")") + (playing ? "playing" : "idle") + R"("})";
    } else if (playing && !cfg.ha_script_entity.empty() && !cfg.ha_token.empty()) {
        // Split "script.foo" -> domain="script", service="foo" (or script/turn_on)
        url = base + "/api/services/script/turn_on";
        body = std::string(R"({"entity_id":")") + cfg.ha_script_entity + R"("})";
        use_auth = true;
    } else {
        return;
    }

    esp_http_client_config_t hcfg{};
    hcfg.url = url.c_str();
    hcfg.method = HTTP_METHOD_POST;
    hcfg.timeout_ms = 4000;
    esp_http_client_handle_t cli = esp_http_client_init(&hcfg);
    if (!cli) return;

    esp_http_client_set_header(cli, "Content-Type", "application/json");
    std::string auth;
    if (use_auth) {
        auth = "Bearer " + cfg.ha_token;
        esp_http_client_set_header(cli, "Authorization", auth.c_str());
    }
    esp_http_client_set_post_field(cli, body.c_str(), static_cast<int>(body.size()));

    esp_err_t err = esp_http_client_perform(cli);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "HA trigger (%s) HTTP %d", playing ? "playing" : "idle",
                 esp_http_client_get_status_code(cli));
    } else {
        ESP_LOGW(TAG, "HA trigger failed: %s", esp_err_to_name(err));
    }
    esp_http_client_cleanup(cli);
}

static bool fetch_and_decode_art(const std::string& art_url) {
    if (art_url.empty()) return false;

    std::vector<uint8_t> jpeg;
    jpeg.reserve(32768);
    HttpBuf hb{&jpeg, 96 * 1024};

    esp_http_client_config_t hcfg{};
    hcfg.url = art_url.c_str();
    hcfg.method = HTTP_METHOD_GET;
    hcfg.timeout_ms = 6000;
    hcfg.buffer_size = 1024;
    hcfg.event_handler = http_collect_cb;
    hcfg.user_data = &hb;
    esp_http_client_handle_t cli = esp_http_client_init(&hcfg);
    if (!cli) return false;

    esp_err_t err = esp_http_client_perform(cli);
    int status = (err == ESP_OK) ? esp_http_client_get_status_code(cli) : -1;
    esp_http_client_cleanup(cli);

    if (err != ESP_OK || status != 200 || jpeg.size() < 64) {
        ESP_LOGW(TAG, "Art download failed (err=%s status=%d bytes=%u)",
                 esp_err_to_name(err), status, static_cast<unsigned>(jpeg.size()));
        return false;
    }

    auto* decoded = static_cast<uint16_t*>(
        heap_caps_malloc(ART_RGB565_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!decoded) {
        ESP_LOGW(TAG, "Out of PSRAM decoding album art");
        return false;
    }

    esp_jpeg_image_cfg_t jcfg{};
    jcfg.indata = jpeg.data();
    jcfg.indata_size = jpeg.size();
    jcfg.outbuf = reinterpret_cast<uint8_t*>(decoded);
    jcfg.outbuf_size = ART_RGB565_BYTES;
    jcfg.out_format = JPEG_IMAGE_FORMAT_RGB565;
    jcfg.out_scale = JPEG_IMAGE_SCALE_0;
    jcfg.flags.swap_color_bytes = 0; // Native little-endian RGB565 for LVGL 9 (swapped on SPI flush)

    esp_jpeg_image_output_t outimg{};
    err = esp_jpeg_decode(&jcfg, &outimg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "JPEG decode failed: %s (size=%u)", esp_err_to_name(err), static_cast<unsigned>(jpeg.size()));
        heap_caps_free(decoded);
        return false;
    }

    auto& st = app_state();
    xSemaphoreTake(st.lock, portMAX_DELAY);
    if (st.art_rgb565) {
        if (outimg.width == ART_WIDTH && outimg.height == ART_HEIGHT) {
            memcpy(st.art_rgb565, decoded, ART_RGB565_BYTES);
        } else {
            // Nearest-neighbor blit if dimensions differ slightly
            memset(st.art_rgb565, 0, ART_RGB565_BYTES);
            for (int y = 0; y < ART_HEIGHT; ++y) {
                int sy = (y * outimg.height) / ART_HEIGHT;
                for (int x = 0; x < ART_WIDTH; ++x) {
                    int sx = (x * outimg.width) / ART_WIDTH;
                    st.art_rgb565[y * ART_WIDTH + x] = decoded[sy * outimg.width + sx];
                }
            }
        }
        st.track.has_art = true;
        st.track.art_version++;
    }
    xSemaphoreGive(st.lock);

    heap_caps_free(decoded);
    ESP_LOGI(TAG, "Decoded album art (%dx%d -> %dx%d)", outimg.width, outimg.height, ART_WIDTH, ART_HEIGHT);
    return true;
}

static void clear_remote_metadata(const AppConfig& cfg) {
    if (cfg.shazam_url.empty() || !wifi_portal_is_connected()) return;
    std::string url = trim_slash(cfg.shazam_url) + "/api/metadata";
    esp_http_client_config_t hcfg{};
    hcfg.url = url.c_str();
    hcfg.method = HTTP_METHOD_DELETE;
    hcfg.timeout_ms = 4000;
    esp_http_client_handle_t cli = esp_http_client_init(&hcfg);
    if (!cli) return;
    esp_err_t err = esp_http_client_perform(cli);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Cleared Unraid/HA now-playing metadata (HTTP %d)", esp_http_client_get_status_code(cli));
    }
    esp_http_client_cleanup(cli);
}

// Returns true if a real song was matched (false on miss or funny mystery placeholder)
static bool run_recognition(const AppConfig& cfg, bool manual) {
    if (cfg.shazam_url.empty() || !wifi_portal_is_connected()) {
        return false;
    }

    auto& st = app_state();
    st.recognizing.store(true);
    std::string base = trim_slash(cfg.shazam_url);
    const std::string q_manual = manual ? "?manual=1" : "";

    std::vector<uint8_t> resp_body;
    resp_body.reserve(2048);
    HttpBuf hb{&resp_body, 16 * 1024};

    esp_err_t err = ESP_FAIL;
    int status = -1;

    // 1. Prefer zero-upload /api/recognize-live when Unraid is already pulling our live WAV stream!
    //    Uses 0 KB of ESP32 2.4 GHz Wi-Fi upload bandwidth; seamlessly falls back on 404/409.
    const bool has_stream_listener = st.mp3_listeners.load(std::memory_order_relaxed) > 0;
    if (has_stream_listener) {
        std::string live_url = base + "/api/recognize-live" + q_manual;
        esp_http_client_config_t lcfg{};
        lcfg.url = live_url.c_str();
        lcfg.method = HTTP_METHOD_POST;
        lcfg.timeout_ms = 25000;
        lcfg.buffer_size = 2048;
        lcfg.event_handler = http_collect_cb;
        lcfg.user_data = &hb;
        esp_http_client_handle_t lcli = esp_http_client_init(&lcfg);
        if (lcli) {
            esp_http_client_set_post_field(lcli, "", 0);
            ESP_LOGI(TAG, "Requesting live Shazam from Unraid buffer (0 KB upload): %s", live_url.c_str());
            err = esp_http_client_perform(lcli);
            status = (err == ESP_OK) ? esp_http_client_get_status_code(lcli) : -1;
            esp_http_client_cleanup(lcli);
        }
        if (err != ESP_OK || (status != 200)) {
            if (status == 404 || status == 409) {
                ESP_LOGI(TAG, "Unraid live buffer unavailable (HTTP %d); falling back to paced WAV clip upload", status);
                resp_body.clear();
                err = ESP_FAIL;
                status = -1;
            }
        }
    }

    // 2. Fallback: paced 117 KB WAV clip upload (used if Unraid relay isn't streaming or isn't updated yet)
    if (status != 200 && err != ESP_OK) {
        std::vector<uint8_t> wav;
        if (!usb_audio_snapshot_shazam_wav(wav, 5)) {
            xSemaphoreTake(st.lock, portMAX_DELAY);
            st.last_shazam_status = "Waiting for 5s of audio...";
            xSemaphoreGive(st.lock);
            st.recognizing.store(false);
            return false;
        }

        std::string url = base + "/api/recognize-clip" + q_manual;
        esp_http_client_config_t hcfg{};
        hcfg.url = url.c_str();
        hcfg.method = HTTP_METHOD_POST;
        hcfg.timeout_ms = 25000;
        hcfg.buffer_size = 2048;
        hcfg.buffer_size_tx = 2048;
        esp_http_client_handle_t cli = esp_http_client_init(&hcfg);
        if (!cli) {
            st.recognizing.store(false);
            return false;
        }

        esp_http_client_set_header(cli, "Content-Type", "audio/wav");

        ESP_LOGI(TAG, "Posting %u KB WAV clip (paced) to %s", static_cast<unsigned>(wav.size() / 1024), url.c_str());

        // Stream in ultra-gentle 2*MSS (2880 B) paced chunks (~72 KB/s) so 2.4 GHz Wi-Fi stays wide open
        err = esp_http_client_open(cli, static_cast<int>(wav.size()));
        if (err == ESP_OK) {
            static constexpr size_t PACE_CHUNK = 2 * 1440; // 2880 bytes = exact 2x TCP MSS
            size_t sent = 0;
            while (sent < wav.size()) {
                const size_t n = std::min(PACE_CHUNK, wav.size() - sent);
                const int w = esp_http_client_write(cli, reinterpret_cast<const char*>(wav.data() + sent), static_cast<int>(n));
                if (w <= 0) {
                    err = ESP_FAIL;
                    break;
                }
                sent += static_cast<size_t>(w);
                if (sent < wav.size()) {
                    vTaskDelay(pdMS_TO_TICKS(40));
                }
            }
        }

        // Free WAV buffer before reading response / downloading JPEG
        wav.clear();
        wav.shrink_to_fit();

        if (err == ESP_OK) {
            const int64_t content_len = esp_http_client_fetch_headers(cli);
            status = esp_http_client_get_status_code(cli);
            if (content_len >= 0 || esp_http_client_is_chunked_response(cli)) {
                char buf[512];
                while (resp_body.size() < hb.max_bytes) {
                    const int r = esp_http_client_read(cli, buf, sizeof(buf));
                    if (r < 0) {
                        err = ESP_FAIL;
                        break;
                    }
                    if (r == 0) {
                        break;
                    }
                    const size_t space = hb.max_bytes - resp_body.size();
                    const size_t take = std::min(space, static_cast<size_t>(r));
                    resp_body.insert(resp_body.end(), reinterpret_cast<uint8_t*>(buf),
                                     reinterpret_cast<uint8_t*>(buf) + take);
                }
            }
        }

        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
    }

    if (err != ESP_OK || status != 200) {
        ESP_LOGW(TAG, "Shazam request failed (err=%s status=%d)", esp_err_to_name(err), status);
        xSemaphoreTake(st.lock, portMAX_DELAY);
        st.last_shazam_status = (err != ESP_OK) ? "Shazam server unreachable" : "No match found";
        xSemaphoreGive(st.lock);
        st.recognizing.store(false);
        return false;
    }

    JsonDocument doc;
    DeserializationError jerr = deserializeJson(doc, resp_body.data(), resp_body.size());
    if (jerr) {
        ESP_LOGW(TAG, "Invalid Shazam JSON: %s", jerr.c_str());
        st.recognizing.store(false);
        return false;
    }

    if (!doc["ok"].as<bool>()) {
        const char* emsg = doc["error"] | "No match";
        xSemaphoreTake(st.lock, portMAX_DELAY);
        st.last_shazam_status = emsg;
        xSemaphoreGive(st.lock);
        st.recognizing.store(false);
        return false;
    }

    const bool is_mystery = doc["is_mystery"] | false;
    std::string title = doc["title"] | "";
    std::string artist = doc["artist"] | "";
    std::string album = doc["album"] | "";
    std::string src = doc["source"] | (is_mystery ? "Mystery Vinyl" : "Shazam");
    std::string art_path = doc["art_path"] | "";

    bool art_changed = false;
    std::string full_art_url;
    if (!art_path.empty()) {
        full_art_url = (art_path.rfind("http", 0) == 0) ? art_path : (base + art_path);
        art_changed = (full_art_url != s_last_art_url) || !st.track.has_art;
    }

    xSemaphoreTake(st.lock, portMAX_DELAY);
    st.track.title = title;
    st.track.artist = artist;
    st.track.album = album;
    st.track.source = src;
    st.last_shazam_status = is_mystery ? ("Mystery: " + title) : ("Matched: " + artist + " - " + title);
    xSemaphoreGive(st.lock);

    ESP_LOGI(TAG, "%s: %s - %s (%s)", is_mystery ? "Mystery placeholder" : "Recognized",
             artist.c_str(), title.c_str(), album.c_str());

    if (art_changed && !full_art_url.empty()) {
        if (fetch_and_decode_art(full_art_url)) {
            s_last_art_url = full_art_url;
        }
    }

    st.recognizing.store(false);
    return !is_mystery;
}

static void shazam_task(void*) {
    bool prev_signal = false;
    int64_t signal_started_us = 0;
    int64_t last_rec_us = 0;
    bool did_initial_rec = false;
    bool real_match_found = false;
    int fast_retries_done = 0;

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(50));
        if (!wifi_portal_is_connected()) {
            continue;
        }

        const AppConfig cfg = app_config_get();
        auto& st = app_state();
        const bool sig = st.signal_present.load(std::memory_order_relaxed);
        const int64_t now_us = esp_timer_get_time();

        // Edge detection on needle drop / silence
        if (sig != prev_signal) {
            prev_signal = sig;
            fire_ha_trigger(cfg, sig);
            if (sig) {
                signal_started_us = now_us;
                did_initial_rec = false;
                real_match_found = false;
                fast_retries_done = 0;
            } else {
                xSemaphoreTake(st.lock, portMAX_DELAY);
                st.track.title.clear();
                st.track.artist.clear();
                st.track.album.clear();
                st.track.source.clear();
                st.track.has_art = false;
                st.track.art_version++;
                xSemaphoreGive(st.lock);
                s_last_art_url.clear();
                clear_remote_metadata(cfg);
            }
        }

        // Manual "Recognize Now" request
        if (s_trigger_now.exchange(false)) {
            if (run_recognition(cfg, true)) {
                real_match_found = true;
            }
            last_rec_us = esp_timer_get_time();
            did_initial_rec = true;
            continue;
        }

        // Phone-style progressive auto recognition:
        //   1. First check 18s after needle drops (past lead-in groove & quiet intro -> full 12s of pure music!)
        //   2. If still unmatched / showing mystery placeholder, fast-retry at t+32s and t+46s
        //   3. Ongoing checks on your normal recognize_interval_s (e.g. 40-60s).
        const bool audio_loud_now = st.rms_avg_dbfs.load(std::memory_order_relaxed) >= (cfg.threshold_dbfs - 1.0f);
        if (cfg.auto_recognize && !cfg.shazam_url.empty() && sig && audio_loud_now) {
            if (!did_initial_rec && (now_us - signal_started_us) >= 18'000'000LL) {
                real_match_found = run_recognition(cfg, false);
                last_rec_us = esp_timer_get_time();
                did_initial_rec = true;
            } else if (did_initial_rec && !real_match_found && fast_retries_done < 2 &&
                       (now_us - last_rec_us) >= 14'000'000LL) {
                fast_retries_done++;
                if (run_recognition(cfg, false)) {
                    real_match_found = true;
                }
                last_rec_us = esp_timer_get_time();
            } else if (did_initial_rec &&
                       (now_us - last_rec_us) >= static_cast<int64_t>(cfg.recognize_interval_s) * 1'000'000LL) {
                if (run_recognition(cfg, false)) {
                    real_match_found = true;
                }
                last_rec_us = esp_timer_get_time();
            }
        }
    }
}

void shazam_client_init() {
    // Lowest priority on Core 0, stack in PSRAM so internal DRAM stays spacious for Wi-Fi/USB/Sendspin
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        shazam_task, "shazam_cli", 8192, nullptr, 1, nullptr, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        ok = xTaskCreatePinnedToCore(shazam_task, "shazam_cli", 8192, nullptr, 1, nullptr, 0);
    }
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to start shazam_cli task (out of memory)!");
    } else {
        ESP_LOGI(TAG, "Shazam & HA trigger task started");
    }
}

void shazam_client_trigger_now() {
    s_trigger_now.store(true);
}

void shazam_client_set_manual(const std::string& title, const std::string& artist, const std::string& album) {
    auto& st = app_state();
    xSemaphoreTake(st.lock, portMAX_DELAY);
    st.track.title = title;
    st.track.artist = artist;
    st.track.album = album;
    st.track.source = "Manual";
    st.track.has_art = false;
    st.track.art_version++;
    st.last_shazam_status = "Manual metadata set";
    xSemaphoreGive(st.lock);
    s_last_art_url.clear();
}

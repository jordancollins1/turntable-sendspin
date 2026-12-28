#include "sendspin_service.hpp"

#include "app_config.hpp"
#include "app_state.hpp"
#include "wifi_portal.hpp"

#include "sendspin/client.h"
#include "sendspin/config.h"
#include "sendspin/source_role.h"
#include "sendspin/types.h"

#include "esp_log.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include <atomic>
#include <memory>
#include <optional>
#include <string>

static const char* TAG = "sendspin_svc";
static const char* SENDSPIN_NVS_NS = "sendspin";

using namespace sendspin;

namespace {

class NvsPersistenceProvider final : public SendspinPersistenceProvider {
public:
    NvsPersistenceProvider() {
        esp_err_t err = nvs_open(SENDSPIN_NVS_NS, NVS_READWRITE, &handle_);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to open NVS '%s': %s", SENDSPIN_NVS_NS, esp_err_to_name(err));
            handle_ = 0;
        }
    }

    ~NvsPersistenceProvider() override {
        if (handle_) {
            nvs_close(handle_);
        }
    }

    std::optional<size_t> read_blob(std::string_view key, std::span<uint8_t> out) override {
        if (!handle_) return std::nullopt;
        std::string k(key);
        size_t len = out.size();
        esp_err_t err = nvs_get_blob(handle_, k.c_str(), out.data(), &len);
        if (err != ESP_OK) return std::nullopt;
        return len;
    }

    bool write_blob(std::string_view key, std::span<const uint8_t> data) override {
        if (!handle_) return false;
        std::string k(key);
        esp_err_t err = nvs_set_blob(handle_, k.c_str(), data.data(), data.size());
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "nvs_set_blob(%s) failed: %s", k.c_str(), esp_err_to_name(err));
            return false;
        }
        return true;
    }

    bool commit() override {
        if (!handle_) return false;
        esp_err_t err = nvs_commit(handle_);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "nvs_commit failed: %s", esp_err_to_name(err));
            return false;
        }
        return true;
    }

private:
    nvs_handle_t handle_{0};
};

class EspNetworkProvider final : public SendspinNetworkProvider {
public:
    bool is_network_ready() override {
        return wifi_portal_is_connected();
    }
};

class TurntableSourceListener final : public SourceRoleListener {
public:
    void on_streaming_started() override {
        app_state().sendspin_streaming.store(true, std::memory_order_relaxed);
        ESP_LOGI(TAG, "Music Assistant started turntable audio stream");
    }

    void on_streaming_stopped() override {
        app_state().sendspin_streaming.store(false, std::memory_order_relaxed);
        ESP_LOGI(TAG, "Music Assistant stopped turntable audio stream");
    }
};

class TurntableClientListener final : public SendspinClientListener {
public:
    void on_request_high_performance() override {
        esp_wifi_set_ps(WIFI_PS_NONE);
    }

    void on_release_high_performance() override {
        // Keep Wi-Fi awake permanently for jitter-free real-time vinyl streaming
        esp_wifi_set_ps(WIFI_PS_NONE);
    }

    void on_pairing_attempt(std::string_view server_id) override {
        ESP_LOGI(TAG, "Pairing started with server %.*s",
                 static_cast<int>(server_id.size()), server_id.data());
    }

    void on_paired(std::string_view server_id) override {
        ESP_LOGI(TAG, "Paired with server %.*s",
                 static_cast<int>(server_id.size()), server_id.data());
        auto& st = app_state();
        xSemaphoreTake(st.lock, portMAX_DELAY);
        st.pairing_code.clear();
        st.pairing_window_prompt = false;
        xSemaphoreGive(st.lock);
    }

    void on_pairing_aborted(std::string_view server_id, SendspinPairAbortReason reason) override {
        ESP_LOGW(TAG, "Pairing aborted (reason=%d) for server %.*s",
                 static_cast<int>(reason), static_cast<int>(server_id.size()), server_id.data());
        auto& st = app_state();
        xSemaphoreTake(st.lock, portMAX_DELAY);
        st.pairing_code.clear();
        st.pairing_window_prompt = false;
        xSemaphoreGive(st.lock);
    }

    void on_pairing_code(std::string_view code, SendspinPairingCodeFormat) override {
        ESP_LOGI(TAG, ">>> PAIRING CODE: %.*s <<<", static_cast<int>(code.size()), code.data());
        auto& st = app_state();
        xSemaphoreTake(st.lock, portMAX_DELAY);
        st.pairing_code.assign(code.data(), code.size());
        st.pairing_window_prompt = false;
        xSemaphoreGive(st.lock);
    }

    void on_clear_pairing_code() override {
        auto& st = app_state();
        xSemaphoreTake(st.lock, portMAX_DELAY);
        st.pairing_code.clear();
        xSemaphoreGive(st.lock);
    }

    void on_open_pairing_window() override {
        ESP_LOGI(TAG, "Pairing window gesture requested — press BOOT button or click Approve in Web UI");
        auto& st = app_state();
        xSemaphoreTake(st.lock, portMAX_DELAY);
        st.pairing_window_prompt = true;
        xSemaphoreGive(st.lock);
    }

    void on_close_pairing_window() override {
        auto& st = app_state();
        xSemaphoreTake(st.lock, portMAX_DELAY);
        st.pairing_window_prompt = false;
        xSemaphoreGive(st.lock);
    }
};

} // namespace

static std::unique_ptr<SendspinClient> s_client;
static SourceRole* s_source = nullptr;
static std::atomic<bool> s_ready_for_audio{false};

static SendspinCodecFormat parse_codec(const std::string& codec) {
    if (codec == "pcm") return SendspinCodecFormat::PCM;
#if defined(SENDSPIN_ENABLE_OPUS) || defined(CONFIG_SENDSPIN_ENABLE_OPUS)
    if (codec == "opus") return SendspinCodecFormat::OPUS;
#endif
    return SendspinCodecFormat::FLAC;
}

static void sendspin_task(void*) {
    auto cfg = app_config_get();

    static NvsPersistenceProvider persistence;
    static EspNetworkProvider network;
    static TurntableSourceListener source_listener;
    static TurntableClientListener client_listener;

    SendspinClientConfig c_cfg;
    c_cfg.name = cfg.device_name;
    c_cfg.product_name = "ESP32-S3 Turntable Controller";
    c_cfg.manufacturer = "DIY";
    c_cfg.software_version = "1.0.0";
    c_cfg.server_port = cfg.sendspin_port;
    c_cfg.httpd_ctrl_port = 0; // Uses ESP_HTTPD_DEF_CTRL_PORT + 1 so port 80 Web UI never conflicts
    c_cfg.pairing_code_out_channels = {SendspinPairingCodeChannel::DISPLAY};
    c_cfg.pairing_code_formats = {SendspinPairingCodeFormat::DIGITS};
    c_cfg.inbound_ring_location = MemoryLocation::PREFER_EXTERNAL;
    c_cfg.noise_buffer_location = MemoryLocation::PREFER_EXTERNAL;
    c_cfg.protocol_task_psram_stack = true;
    c_cfg.httpd_psram_stack = true;
    c_cfg.protocol_task_priority = 6;
    c_cfg.httpd_priority = 6;

    s_client = std::make_unique<SendspinClient>(std::move(c_cfg));
    s_client->set_network_provider(&network);
    s_client->set_persistence_provider(&persistence);
    s_client->set_listener(&client_listener);

    SourceRoleConfig s_cfg;
    s_cfg.codec = parse_codec(cfg.codec);
    s_cfg.sample_rate = 48000;
    s_cfg.channels = 2;
    s_cfg.bit_depth = 16;
    // 30 ms for FLAC/PCM (smooth ~2.5 KB FLAC frames, 33% less WS/Noise overhead); 20 ms for Opus (Opus requires 5/10/20/40/60)
    s_cfg.chunk_duration_ms = (s_cfg.codec == SendspinCodecFormat::OPUS) ? 20 : 30;
    s_cfg.capture_buffer_ms = 2000;    // 2.0s PSRAM jitter cushion rides out 2.4 GHz Wi-Fi interference bursts cleanly
    s_cfg.opus_bitrate = 128000;       // Transparent music quality with low ESP32-S3 CPU budget
    s_cfg.opus_complexity = 1;         // Fast real-time CELT encode on ESP32-S3
    s_cfg.line_sense = true;           // Required by published sendspin-cpp so set_signal() triggers MA auto-play!
    s_cfg.buffer_location = MemoryLocation::PREFER_EXTERNAL;
    s_cfg.psram_stack = false;         // Tiny (~5.5 KB) internal SRAM stack speeds up FLAC/Opus encoding cleanly
    s_cfg.priority = 4;                // Above Web UI/Display/Shazam (1-2), below protocol/httpd TX (6)

    auto& source = s_client->add_source(std::move(s_cfg));
    source.set_listener(&source_listener);
    s_source = &source;

    if (!s_client->start()) {
        ESP_LOGE(TAG, "SendspinClient::start() failed!");
        vTaskDelete(nullptr);
        return;
    }

    s_ready_for_audio.store(true);

    auto& st = app_state();
    st.sendspin_started.store(true);
    xSemaphoreTake(st.lock, portMAX_DELAY);
    st.sendspin_client_id = s_client->client_id();
    if (const auto tok = s_client->client_pairing_token(); tok.has_value()) {
        st.sendspin_pairing_token.assign(tok->data(), tok->size());
    }
    xSemaphoreGive(st.lock);

    ESP_LOGI(TAG, "Sendspin source started on :%u (codec=%s, client_id=%s)",
             cfg.sendspin_port, cfg.codec.c_str(), st.sendspin_client_id.c_str());

    if (!cfg.sendspin_server_url.empty()) {
        ESP_LOGI(TAG, "Dialing configured Sendspin server: %s", cfg.sendspin_server_url.c_str());
        s_client->connect_to(cfg.sendspin_server_url);
    }

    std::optional<bool> last_signal;
    while (true) {
        s_client->loop();

        const bool paired = s_client->is_paired();
        const bool connected = s_client->is_connected();
        st.sendspin_paired.store(paired, std::memory_order_relaxed);
        st.sendspin_connected.store(connected, std::memory_order_relaxed);

        const bool sig = st.signal_present.load(std::memory_order_relaxed);
        if (last_signal != sig) {
            last_signal = sig;
            s_source->set_signal(sig ? SourceSignal::PRESENT : SourceSignal::ABSENT);
            ESP_LOGI(TAG, "Published Sendspin source signal: %s", sig ? "PRESENT" : "ABSENT");
        }

        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

void sendspin_service_init() {
    xTaskCreatePinnedToCore(sendspin_task, "sendspin_loop", 6144, nullptr, 5, nullptr, 0);
}

void sendspin_service_write_audio(const uint8_t* pcm_bytes, size_t len, int64_t capture_time_us) {
    if (!s_ready_for_audio.load(std::memory_order_relaxed) || !s_source) return;
    if (!app_state().sendspin_streaming.load(std::memory_order_relaxed)) return;

    if (!s_source->write_audio(pcm_bytes, len, capture_time_us)) {
        app_state().dropped_writes.fetch_add(1, std::memory_order_relaxed);
    }
}

void sendspin_service_confirm_pairing_window() {
    if (s_client) {
        s_client->confirm_pairing_window();
        ESP_LOGI(TAG, "Sendspin pairing window opened/confirmed (5 min)");
    }
}

void sendspin_service_cancel_pairing_window() {
    if (s_client) {
        s_client->cancel_pairing_window();
    }
}

void sendspin_service_clear_pairings() {
    nvs_handle_t h = 0;
    if (nvs_open(SENDSPIN_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
        ESP_LOGW(TAG, "Cleared Sendspin pairing storage");
    }
}

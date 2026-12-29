#include "web_ui.hpp"

#include "app_config.hpp"
#include "app_state.hpp"
#include "display_st7789.hpp"
#include "log_buffer.hpp"
#include "sendspin_service.hpp"
#include "shazam_client.hpp"
#include "wifi_portal.hpp"

#include <ArduinoJson.h>
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

static const char* TAG = "web_ui";
static httpd_handle_t s_httpd = nullptr;

static const char INDEX_HTML[] = R"HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Turntable Controller</title>
<style>
:root{--bg:#0e1012;--panel:#171a1e;--line:#2c3138;--ink:#f5f2eb;--muted:#9ea4ad;--gold:#e9b44c;--green:#6fd697;--red:#ef7770}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--ink);font:15px/1.45 system-ui,-apple-system,sans-serif;padding:20px 16px 48px}
.wrap{max-width:920px;margin:auto}
header{display:flex;justify-content:space-between;align-items:center;gap:12px;margin-bottom:20px;flex-wrap:wrap}
h1{margin:0;font-size:24px;font-weight:700}
.eyebrow{color:var(--gold);font-size:11px;letter-spacing:.14em;text-transform:uppercase}
.pill{border:1px solid var(--line);border-radius:999px;padding:6px 12px;font-size:12px;color:var(--muted)}
.grid{display:grid;grid-template-columns:1fr 1fr;gap:14px}
.card{background:var(--panel);border:1px solid var(--line);border-radius:12px;padding:18px}
.wide{grid-column:1/-1}
h2{margin:0 0 12px;font-size:16px;color:var(--gold)}
.row{display:flex;justify-content:space-between;padding:7px 0;border-bottom:1px solid var(--line);font-size:14px}
.row span{color:var(--muted)}
.vu-wrap{height:12px;background:#0b0d0f;border:1px solid var(--line);border-radius:6px;overflow:hidden;margin:10px 0}
.vu-bar{height:100%;width:0%;background:linear-gradient(90deg,var(--green) 0 70%,var(--gold) 70% 90%,var(--red) 90%);transition:width .12s}
label{display:block;font-size:12px;color:var(--muted);margin:10px 0 4px}
input,select{width:100%;padding:9px 10px;border-radius:7px;border:1px solid var(--line);background:#0c0e10;color:var(--ink);font-size:14px}
.two{display:grid;grid-template-columns:1fr 1fr;gap:10px}
.btns{display:flex;gap:8px;flex-wrap:wrap;margin-top:14px}
button{border:0;border-radius:7px;padding:10px 14px;font-weight:700;cursor:pointer;background:var(--gold);color:#17120a}
button.sec{background:#262a30;color:var(--ink);border:1px solid #393f47}
button.danger{background:#472222;color:#ffb4ae;border:1px solid #6b2f2f}
.pin{font:700 34px ui-monospace,monospace;letter-spacing:.14em;color:var(--gold);margin:8px 0}
.note{font-size:12px;color:var(--muted);margin-top:6px}
.chk{display:flex;align-items:center;gap:8px;margin-top:10px}
.chk input{width:auto}
#toast{position:fixed;bottom:16px;right:16px;background:#232830;border:1px solid var(--gold);padding:10px 14px;border-radius:8px;display:none}
@media(max-width:740px){.grid,.two{grid-template-columns:1fr}}
</style>
</head>
<body>
<div class="wrap">
<header>
  <div><div class="eyebrow">ESP32-S3 Direct Sendspin Source</div><h1 id="hdr-name">Turntable</h1></div>
  <div class="pill" id="hdr-status">Connecting...</div>
</header>

<div class="grid">
  <section class="card">
    <h2>Live Status</h2>
    <div class="row"><span>USB Preamp</span><strong id="st-usb">—</strong></div>
    <div class="row"><span>Sendspin</span><strong id="st-ss">—</strong></div>
    <div class="row"><span>Lossless WAV Cast</span><strong id="st-mp3">—</strong></div>
    <div class="row"><span>Line Sense</span><strong id="st-sig">—</strong></div>
    <div class="row"><span>Audio Level</span><strong id="st-db">-96 dBFS</strong></div>
    <div class="vu-wrap"><div class="vu-bar" id="vu"></div></div>
    <div class="row"><span>Now Playing</span><strong id="st-track">—</strong></div>
    <div class="row"><span>Shazam</span><strong id="st-shazam">—</strong></div>
    <div class="btns">
      <button onclick="openPairing()">Open Pairing (5m)</button>
      <button class="sec" onclick="recognizeNow()">Recognize Now</button>
    </div>
    <div id="pin-box" style="display:none;margin-top:10px;padding:10px;border:1px solid var(--gold);border-radius:8px">
      <div class="eyebrow">Sendspin Pairing PIN</div>
      <div class="pin" id="st-pin"></div>
      <div class="note">Enter this code in Music Assistant &rarr; Sendspin Source.</div>
    </div>
  </section>

  <section class="card">
    <h2>Wi-Fi &amp; Device</h2>
    <label>Wi-Fi SSID</label><input id="wifi_ssid" placeholder="Your Wi-Fi network">
    <label>Wi-Fi Password</label><input id="wifi_pass" type="password" placeholder="Leave blank to keep unchanged">
    <div class="two">
      <div><label>Device Name</label><input id="device_name"></div>
      <div><label>mDNS Host (.local)</label><input id="mdns_host"></div>
    </div>
    <div class="two">
      <div><label>Sendspin Codec</label>
        <select id="codec"><option value="flac">FLAC (Lossless)</option><option value="pcm">PCM (Raw 48kHz)</option><option value="opus">Opus (Low BW)</option></select>
      </div>
      <div><label>Sendspin Port</label><input id="sendspin_port" type="number"></div>
    </div>
    <label>Optional Sendspin Server URL (blank = auto mDNS)</label>
    <input id="sendspin_server_url" placeholder="ws://homeassistant.local:8928/sendspin">
  </section>

  <section class="card">
    <h2>Needle Drop &amp; Display</h2>
    <div class="two">
      <div><label>Trigger Threshold (dBFS)</label><input id="threshold_dbfs" type="number" step="1"></div>
      <div><label>Start Hold (ms)</label><input id="present_hold_ms" type="number" step="50"></div>
    </div>
    <div class="two">
      <div><label>Silence Timeout (ms)</label><input id="absent_hold_ms" type="number" step="500"></div>
      <div><label>Screen Brightness (%)</label><input id="brightness" type="range" min="5" max="100"></div>
    </div>
    <div class="two">
      <div><label>Screen X Offset (px)</label><input id="gap_x" type="number" min="0" max="120"></div>
      <div><label>Screen Y Offset (px)</label><input id="gap_y" type="number" min="0" max="120"></div>
    </div>
    <label class="chk"><input type="checkbox" id="flip_display"> Flip ST7789 180&deg;</label>
    <label class="chk"><input type="checkbox" id="invert_colors"> Invert IPS Colors</label>
    <label class="chk"><input type="checkbox" id="sleep_when_idle"> Turn screen OFF when idle</label>
    <label class="chk"><input type="checkbox" id="usb_swap_dp_dm"> Swap USB D+/D&minus; (GPIO 19 &harr; 20)</label>
  </section>

  <section class="card">
    <h2>Shazam (Unraid) &amp; Optional HA Trigger</h2>
    <label>Unraid Shazam Service URL (optional)</label>
    <input id="shazam_url" placeholder="http://192.168.1.50:8383">
    <div class="two">
      <div><label>Recheck Interval (sec)</label><input id="recognize_interval_s" type="number"></div>
      <div style="padding-top:24px"><label class="chk"><input type="checkbox" id="auto_recognize"> Auto Shazam</label></div>
    </div>
    <label>Home Assistant URL (optional fallback trigger)</label>
    <input id="ha_url" placeholder="http://homeassistant.local:8123">
    <div class="two">
      <div><label>HA Webhook ID</label><input id="ha_webhook_id" placeholder="turntable_signal"></div>
      <div><label>Or HA Script Entity</label><input id="ha_script_entity" placeholder="script.play_turntable"></div>
    </div>
    <label>HA Long-Lived Token (only if using script)</label>
    <input id="ha_token" type="password" placeholder="Leave blank to keep unchanged">
  </section>

  <section class="card wide">
    <h2>Save, OTA Update &amp; Maintenance</h2>
    <div class="btns">
      <button onclick="saveConfig(false)">Save Settings</button>
      <button class="sec" onclick="saveConfig(true)">Save &amp; Reboot</button>
      <button class="sec" onclick="rebootNow()">Reboot Now</button>
      <button class="sec" onclick="clearPairings()">Unpair Sendspin</button>
      <button class="danger" onclick="factoryReset()">Factory Reset</button>
    </div>
    <div style="margin-top:16px;padding-top:14px;border-top:1px solid var(--line)">
      <label>OTA Firmware Update (.bin)</label>
      <div class="btns">
        <input id="ota-file" type="file" accept=".bin" style="max-width:340px">
        <button class="sec" onclick="uploadOta()">Flash OTA</button>
      </div>
      <div class="note" id="ota-status">Client ID: <span id="st-cid">—</span></div>
    </div>
  </section>

  <section class="card wide">
    <div style="display:flex;justify-content:space-between;align-items:center;gap:10px;margin-bottom:10px;flex-wrap:wrap">
      <h2 style="margin:0">Live Wi-Fi Logs</h2>
      <div style="display:flex;align-items:center;gap:10px">
        <label class="chk" style="margin:0"><input type="checkbox" id="auto-logs"> Auto-refresh (3s)</label>
        <button class="sec" style="padding:6px 10px;font-size:12px" onclick="pollLogs()">Refresh Logs</button>
      </div>
    </div>
    <pre id="logs" style="margin:0;background:#0a0c0e;border:1px solid var(--line);border-radius:8px;padding:12px;max-height:260px;overflow:auto;font:12px/1.45 ui-monospace,monospace;color:#b8c0cc;white-space:pre-wrap">Click "Refresh Logs" to view logs (off by default to save Wi-Fi bandwidth for FLAC).</pre>
  </section>
</div>
</div>
<div id="toast"></div>
<script>
const $=id=>document.getElementById(id);
function toast(m){const t=$('toast');t.textContent=m;t.style.display='block';setTimeout(()=>t.style.display='none',3500)}

async function loadConfig(){
  const r=await fetch('/api/config');const c=await r.json();
  ['wifi_ssid','device_name','mdns_host','codec','sendspin_port','sendspin_server_url',
   'threshold_dbfs','present_hold_ms','absent_hold_ms','brightness','gap_x','gap_y',
   'shazam_url','recognize_interval_s','ha_url','ha_webhook_id','ha_script_entity'].forEach(k=>{if($(k))$(k).value=c[k]??''});
  $('flip_display').checked=!!c.flip_display;
  $('invert_colors').checked=!!c.invert_colors;
  $('sleep_when_idle').checked=c.sleep_when_idle!==false;
  $('usb_swap_dp_dm').checked=!!c.usb_swap_dp_dm;
  $('auto_recognize').checked=!!c.auto_recognize;
  $('hdr-name').textContent=c.device_name||'Turntable';
}

let pollingPaused=false;
async function pollStatus(){
  if(pollingPaused)return;
  try{
    const r=await fetch('/api/status');const s=await r.json();
    $('hdr-status').textContent=s.ap_mode?('Setup AP: '+s.ap_ssid):(s.wifi_connected?s.ip_addr:'Wi-Fi connecting');
    $('st-usb').textContent=s.usb_connected?(s.usb_product+' ('+(s.sample_rate/1000)+'kHz)'):'Not detected';
    $('st-ss').textContent=s.sendspin_started?(s.sendspin_streaming?'Streaming to MA':(s.sendspin_connected?(s.sendspin_paired?'Paired & Ready':'Connected (Unpaired)'):'Waiting for MA')):'Disabled (Direct Cast Mode)';
    if(s.mp3_stream_url){
      $('st-mp3').innerHTML='<a href="'+s.mp3_stream_url+'" target="_blank" style="color:var(--gold);text-decoration:none">'+(s.mp3_listeners>0?('Casting ('+s.mp3_listeners+' active)'):'Ready (:8080/stream.wav)')+'</a>';
    }else{$('st-mp3').textContent='Waiting for Wi-Fi';}
    $('st-sig').textContent=s.signal_present?'ACTIVE (Playing)':'Idle';
    $('st-db').textContent=s.rms_dbfs.toFixed(1)+' dBFS';
    const pct=Math.max(0,Math.min(100,(s.rms_dbfs+65)/65*100));
    $('vu').style.width=pct+'%';
    $('st-track').textContent=s.track.title?(s.track.artist+' - '+s.track.title):'—';
    $('st-shazam').textContent=s.recognizing?'Listening...':(s.last_shazam_status||'Ready');
    $('st-cid').textContent=s.sendspin_client_id||'—';
    if(s.pairing_code){$('pin-box').style.display='block';$('st-pin').textContent=s.pairing_code}
    else if(s.pairing_window_prompt){$('pin-box').style.display='block';$('st-pin').textContent='APPROVE'}
    else{$('pin-box').style.display='none'}
  }catch(e){}
}

async function saveConfig(reboot){
  const body={
    wifi_ssid:$('wifi_ssid').value.trim(),
    wifi_pass:$('wifi_pass').value,
    device_name:$('device_name').value.trim(),
    mdns_host:$('mdns_host').value.trim(),
    codec:$('codec').value,
    sendspin_port:Number($('sendspin_port').value)||8928,
    sendspin_server_url:$('sendspin_server_url').value.trim(),
    threshold_dbfs:Number($('threshold_dbfs').value),
    present_hold_ms:Number($('present_hold_ms').value),
    absent_hold_ms:Number($('absent_hold_ms').value),
    brightness:Number($('brightness').value),
    gap_x:Number($('gap_x').value)||0,
    gap_y:Number($('gap_y').value)||0,
    flip_display:$('flip_display').checked,
    invert_colors:$('invert_colors').checked,
    sleep_when_idle:$('sleep_when_idle').checked,
    usb_swap_dp_dm:$('usb_swap_dp_dm').checked,
    shazam_url:$('shazam_url').value.trim(),
    auto_recognize:$('auto_recognize').checked,
    recognize_interval_s:Number($('recognize_interval_s').value)||40,
    ha_url:$('ha_url').value.trim(),
    ha_webhook_id:$('ha_webhook_id').value.trim(),
    ha_script_entity:$('ha_script_entity').value.trim(),
    ha_token:$('ha_token').value,
    reboot:reboot
  };
  try{
    toast(reboot?'Saving & rebooting...':'Saving...');
    const r=await fetch('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});
    const d=await r.json();
    if(d.ok&&(reboot||d.rebooting)){
      pollingPaused=true;
      $('logs').textContent='Rebooting ESP32-S3... reloading page in 6 seconds.';
      toast('Saved! Rebooting ESP32...');
      setTimeout(()=>location.reload(),6500);
    }else{
      toast(d.ok?'Settings saved!':'Save failed');
    }
  }catch(e){toast('Save error: '+e.message);}
}

async function rebootNow(){
  try{
    pollingPaused=true;
    await fetch('/api/reboot',{method:'POST'});
    $('logs').textContent='Rebooting ESP32-S3... reloading page in 6 seconds.';
    toast('Rebooting ESP32...');
    setTimeout(()=>location.reload(),6500);
  }catch(e){pollingPaused=false;toast('Reboot failed');}
}

async function openPairing(){await fetch('/api/pairing/open',{method:'POST'});toast('Pairing window open for 5 minutes')}
async function recognizeNow(){await fetch('/api/recognize',{method:'POST'});toast('Shazam clip sent')}
async function clearPairings(){if(!confirm('Clear Sendspin pairings and reboot?'))return;await fetch('/api/pairing/clear',{method:'POST'});toast('Cleared — rebooting...')}
async function factoryReset(){if(!confirm('Erase ALL Wi-Fi & Sendspin settings?'))return;await fetch('/api/factory-reset',{method:'POST'});toast('Resetting...')}

async function uploadOta(){
  const f=$('ota-file').files[0];if(!f){toast('Choose a .bin file first');return}
  $('ota-status').textContent='Uploading '+f.name+'...';
  const r=await fetch('/api/ota',{method:'POST',body:f});
  const d=await r.json();
  $('ota-status').textContent=d.ok?'OTA flashed! Rebooting...':('OTA failed: '+(d.error||'unknown'));
  toast($('ota-status').textContent);
}

loadConfig();pollStatus();setInterval(pollStatus,2500);
async function pollLogs(){if(pollingPaused)return;try{const t=await(await fetch('/api/logs')).text();const el=$('logs');const atBot=el.scrollTop+el.clientHeight>=el.scrollHeight-20;el.textContent=t||'No logs yet.';if(atBot)el.scrollTop=el.scrollHeight;}catch(e){}}
setInterval(()=>{if($('auto-logs').checked)pollLogs();},3000);
</script>
</body>
</html>)HTML";

static esp_timer_handle_t s_reboot_timer = nullptr;

static void reboot_timer_cb(void*) {
    ESP_LOGW(TAG, "Executing scheduled reboot...");
    esp_restart();
}

static void schedule_reboot() {
    if (!s_reboot_timer) {
        esp_timer_create_args_t args{};
        args.callback = reboot_timer_cb;
        args.name = "web_reboot";
        esp_timer_create(&args, &s_reboot_timer);
    }
    if (s_reboot_timer) {
        esp_timer_stop(s_reboot_timer);
        esp_timer_start_once(s_reboot_timer, 600'000ULL);
    } else {
        esp_restart();
    }
}

static std::string read_req_body(httpd_req_t* req, size_t max_len = 8192) {
    size_t len = std::min<size_t>(req->content_len, max_len);
    std::string body(len, '\0');
    size_t got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, body.data() + got, len - got);
        if (r <= 0) break;
        got += static_cast<size_t>(r);
    }
    body.resize(got);
    return body;
}

static esp_err_t send_json(httpd_req_t* req, const JsonDocument& doc, const char* status = "200 OK") {
    std::string out;
    serializeJson(doc, out);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, out.c_str(), static_cast<ssize_t>(out.size()));
}

static esp_err_t handle_index(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handle_favicon(httpd_req_t* req) {
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, nullptr, 0);
}

static esp_err_t handle_captive_redirect(httpd_req_t* req) {
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, nullptr, 0);
}

static esp_err_t handle_logs(httpd_req_t* req) {
    std::string text = log_buffer_snapshot();
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_send(req, text.c_str(), static_cast<ssize_t>(text.size()));
}

static esp_err_t handle_status(httpd_req_t* req) {
    auto& st = app_state();
    JsonDocument doc;
    doc["wifi_connected"] = st.wifi_connected.load();
    doc["ap_mode"] = st.ap_mode.load();
    doc["usb_connected"] = st.usb_connected.load();
    doc["rms_dbfs"] = st.rms_dbfs.load();
    doc["peak_dbfs"] = st.peak_dbfs.load();
    doc["signal_present"] = st.signal_present.load();
    doc["sendspin_started"] = st.sendspin_started.load();
    doc["sendspin_connected"] = st.sendspin_connected.load();
    doc["sendspin_paired"] = st.sendspin_paired.load();
    doc["sendspin_streaming"] = st.sendspin_streaming.load();
    doc["mp3_listeners"] = st.mp3_listeners.load();
    doc["dropped_writes"] = st.dropped_writes.load();
    doc["recognizing"] = st.recognizing.load();

    xSemaphoreTake(st.lock, portMAX_DELAY);
    doc["ip_addr"] = st.ip_addr;
    doc["mp3_stream_url"] = st.ip_addr.empty() ? "" : ("http://" + st.ip_addr + ":8080/stream.wav");
    doc["stream_url"] = st.ip_addr.empty() ? "" : ("http://" + st.ip_addr + ":8080/stream.wav");
    doc["ap_ssid"] = st.ap_ssid;
    doc["usb_product"] = st.usb_product;
    doc["sample_rate"] = st.sample_rate;
    doc["channels"] = st.channels;
    doc["sendspin_client_id"] = st.sendspin_client_id;
    doc["pairing_code"] = st.pairing_code;
    doc["pairing_window_prompt"] = st.pairing_window_prompt;
    doc["last_shazam_status"] = st.last_shazam_status;
    JsonObject tr = doc["track"].to<JsonObject>();
    tr["title"] = st.track.title;
    tr["artist"] = st.track.artist;
    tr["album"] = st.track.album;
    tr["source"] = st.track.source;
    tr["has_art"] = st.track.has_art;
    xSemaphoreGive(st.lock);

    return send_json(req, doc);
}

static esp_err_t handle_get_config(httpd_req_t* req) {
    auto cfg = app_config_get();
    JsonDocument doc;
    doc["wifi_ssid"] = cfg.wifi_ssid;
    doc["device_name"] = cfg.device_name;
    doc["mdns_host"] = cfg.mdns_host;
    doc["codec"] = cfg.codec;
    doc["sendspin_port"] = cfg.sendspin_port;
    doc["sendspin_server_url"] = cfg.sendspin_server_url;
    doc["threshold_dbfs"] = cfg.threshold_dbfs;
    doc["present_hold_ms"] = cfg.present_hold_ms;
    doc["absent_hold_ms"] = cfg.absent_hold_ms;
    doc["shazam_url"] = cfg.shazam_url;
    doc["auto_recognize"] = cfg.auto_recognize;
    doc["recognize_interval_s"] = cfg.recognize_interval_s;
    doc["ha_url"] = cfg.ha_url;
    doc["ha_webhook_id"] = cfg.ha_webhook_id;
    doc["ha_script_entity"] = cfg.ha_script_entity;
    doc["brightness"] = cfg.brightness;
    doc["gap_x"] = cfg.gap_x;
    doc["gap_y"] = cfg.gap_y;
    doc["flip_display"] = cfg.flip_display;
    doc["invert_colors"] = cfg.invert_colors;
    doc["sleep_when_idle"] = cfg.sleep_when_idle;
    doc["usb_swap_dp_dm"] = cfg.usb_swap_dp_dm;
    return send_json(req, doc);
}

static esp_err_t handle_post_config(httpd_req_t* req) {
    std::string body = read_req_body(req);
    JsonDocument doc;
    if (deserializeJson(doc, body)) {
        JsonDocument err;
        err["ok"] = false;
        err["error"] = "Invalid JSON";
        return send_json(req, err, "400 Bad Request");
    }

    AppConfig cur = app_config_get();
    AppConfig next = cur;

    if (doc["wifi_ssid"].is<const char*>()) next.wifi_ssid = doc["wifi_ssid"].as<std::string>();
    if (doc["wifi_pass"].is<const char*>()) {
        std::string p = doc["wifi_pass"].as<std::string>();
        if (!p.empty()) next.wifi_pass = p;
    }
    if (doc["device_name"].is<const char*>()) next.device_name = doc["device_name"].as<std::string>();
    if (doc["mdns_host"].is<const char*>()) next.mdns_host = doc["mdns_host"].as<std::string>();
    if (doc["codec"].is<const char*>()) next.codec = doc["codec"].as<std::string>();
    if (doc["sendspin_port"].is<uint16_t>()) next.sendspin_port = doc["sendspin_port"].as<uint16_t>();
    if (doc["sendspin_server_url"].is<const char*>()) next.sendspin_server_url = doc["sendspin_server_url"].as<std::string>();

    if (doc["threshold_dbfs"].is<float>()) next.threshold_dbfs = doc["threshold_dbfs"].as<float>();
    if (doc["present_hold_ms"].is<uint32_t>()) next.present_hold_ms = doc["present_hold_ms"].as<uint32_t>();
    if (doc["absent_hold_ms"].is<uint32_t>()) next.absent_hold_ms = doc["absent_hold_ms"].as<uint32_t>();

    if (doc["shazam_url"].is<const char*>()) next.shazam_url = doc["shazam_url"].as<std::string>();
    if (doc["auto_recognize"].is<bool>()) next.auto_recognize = doc["auto_recognize"].as<bool>();
    if (doc["recognize_interval_s"].is<uint32_t>()) next.recognize_interval_s = doc["recognize_interval_s"].as<uint32_t>();

    if (doc["ha_url"].is<const char*>()) next.ha_url = doc["ha_url"].as<std::string>();
    if (doc["ha_webhook_id"].is<const char*>()) next.ha_webhook_id = doc["ha_webhook_id"].as<std::string>();
    if (doc["ha_script_entity"].is<const char*>()) next.ha_script_entity = doc["ha_script_entity"].as<std::string>();
    if (doc["ha_token"].is<const char*>()) {
        std::string t = doc["ha_token"].as<std::string>();
        if (!t.empty()) next.ha_token = t;
    }

    if (doc["brightness"].is<uint8_t>()) next.brightness = doc["brightness"].as<uint8_t>();
    if (doc["gap_x"].is<int16_t>()) next.gap_x = doc["gap_x"].as<int16_t>();
    if (doc["gap_y"].is<int16_t>()) next.gap_y = doc["gap_y"].as<int16_t>();
    if (doc["flip_display"].is<bool>()) next.flip_display = doc["flip_display"].as<bool>();
    if (doc["invert_colors"].is<bool>()) next.invert_colors = doc["invert_colors"].as<bool>();
    if (doc["sleep_when_idle"].is<bool>()) next.sleep_when_idle = doc["sleep_when_idle"].as<bool>();
    if (doc["usb_swap_dp_dm"].is<bool>()) next.usb_swap_dp_dm = doc["usb_swap_dp_dm"].as<bool>();

    bool ok = app_config_save(next);
    if (ok) {
        display_st7789_apply_settings(next.brightness, next.flip_display, next.invert_colors, next.sleep_when_idle, next.gap_x, next.gap_y);
    }

    bool need_reboot = doc["reboot"].as<bool>() ||
                       (next.wifi_ssid != cur.wifi_ssid) ||
                       (next.wifi_pass != cur.wifi_pass) ||
                       (next.codec != cur.codec) ||
                       (next.sendspin_port != cur.sendspin_port) ||
                       (next.sendspin_server_url != cur.sendspin_server_url) ||
                       (next.usb_swap_dp_dm != cur.usb_swap_dp_dm);

    JsonDocument resp;
    resp["ok"] = ok;
    resp["rebooting"] = ok && need_reboot;
    esp_err_t res = send_json(req, resp);
    if (ok && need_reboot) {
        schedule_reboot();
    }
    return res;
}

static esp_err_t handle_pairing_open(httpd_req_t* req) {
    sendspin_service_confirm_pairing_window();
    JsonDocument doc;
    doc["ok"] = true;
    return send_json(req, doc);
}

static esp_err_t handle_pairing_clear(httpd_req_t* req) {
    sendspin_service_clear_pairings();
    JsonDocument doc;
    doc["ok"] = true;
    esp_err_t res = send_json(req, doc);
    schedule_reboot();
    return res;
}

static esp_err_t handle_reboot(httpd_req_t* req) {
    JsonDocument doc;
    doc["ok"] = true;
    esp_err_t res = send_json(req, doc);
    schedule_reboot();
    return res;
}

static esp_err_t handle_recognize(httpd_req_t* req) {
    shazam_client_trigger_now();
    JsonDocument doc;
    doc["ok"] = true;
    return send_json(req, doc);
}

static esp_err_t handle_metadata(httpd_req_t* req) {
    std::string body = read_req_body(req);
    JsonDocument doc;
    if (!deserializeJson(doc, body)) {
        shazam_client_set_manual(doc["title"] | "", doc["artist"] | "", doc["album"] | "");
    }
    JsonDocument resp;
    resp["ok"] = true;
    return send_json(req, resp);
}

static esp_err_t handle_factory_reset(httpd_req_t* req) {
    app_config_factory_reset();
    JsonDocument doc;
    doc["ok"] = true;
    esp_err_t res = send_json(req, doc);
    schedule_reboot();
    return res;
}

static esp_err_t handle_ota(httpd_req_t* req) {
    const esp_partition_t* update_part = esp_ota_get_next_update_partition(nullptr);
    JsonDocument resp;
    if (!update_part) {
        resp["ok"] = false;
        resp["error"] = "No OTA partition";
        return send_json(req, resp, "500 Internal Server Error");
    }

    esp_ota_handle_t ota_handle = 0;
    esp_err_t err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
    if (err != ESP_OK) {
        resp["ok"] = false;
        resp["error"] = esp_err_to_name(err);
        return send_json(req, resp, "500 Internal Server Error");
    }

    std::vector<char> buf(4096);
    int remaining = req->content_len;
    while (remaining > 0) {
        int to_read = std::min<int>(remaining, static_cast<int>(buf.size()));
        int r = httpd_req_recv(req, buf.data(), to_read);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) {
            esp_ota_abort(ota_handle);
            resp["ok"] = false;
            resp["error"] = "Upload interrupted";
            return send_json(req, resp, "400 Bad Request");
        }
        err = esp_ota_write(ota_handle, buf.data(), static_cast<size_t>(r));
        if (err != ESP_OK) {
            esp_ota_abort(ota_handle);
            resp["ok"] = false;
            resp["error"] = esp_err_to_name(err);
            return send_json(req, resp, "500 Internal Server Error");
        }
        remaining -= r;
    }

    err = esp_ota_end(ota_handle);
    if (err == ESP_OK) {
        err = esp_ota_set_boot_partition(update_part);
    }
    if (err != ESP_OK) {
        resp["ok"] = false;
        resp["error"] = esp_err_to_name(err);
        return send_json(req, resp, "500 Internal Server Error");
    }

    ESP_LOGI(TAG, "OTA update written to %s; rebooting...", update_part->label);
    resp["ok"] = true;
    esp_err_t res = send_json(req, resp);
    schedule_reboot();
    return res;
}

static esp_err_t handle_404(httpd_req_t* req, httpd_err_code_t) {
    if (wifi_portal_is_ap_mode()) {
        return handle_captive_redirect(req);
    }
    httpd_resp_send_404(req);
    return ESP_OK;
}

void web_ui_init() {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.ctrl_port = ESP_HTTPD_DEF_CTRL_PORT; // Sendspin uses DEF_CTRL_PORT + 1
    cfg.max_uri_handlers = 18;
    cfg.max_open_sockets = 8;
    cfg.recv_wait_timeout = 3;
    cfg.send_wait_timeout = 3;
    cfg.task_priority = 4; // Above mp3_enc (2) & Shazam (1) so Web UI/HA API can never freeze; below MP3 TX (5)
    cfg.core_id = 0;
    cfg.stack_size = 8192;
    cfg.lru_purge_enable = true;

    if (httpd_start(&s_httpd, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start Web UI HTTP server on :80");
        return;
    }

    auto reg = [](const char* uri, httpd_method_t method, esp_err_t (*fn)(httpd_req_t*)) {
        httpd_uri_t u{};
        u.uri = uri;
        u.method = method;
        u.handler = fn;
        httpd_register_uri_handler(s_httpd, &u);
    };

    reg("/", HTTP_GET, handle_index);
    reg("/favicon.ico", HTTP_GET, handle_favicon);
    reg("/generate_204", HTTP_GET, handle_captive_redirect);
    reg("/hotspot-detect.html", HTTP_GET, handle_captive_redirect);
    reg("/connecttest.txt", HTTP_GET, handle_captive_redirect);
    reg("/api/status", HTTP_GET, handle_status);
    reg("/api/logs", HTTP_GET, handle_logs);
    reg("/api/config", HTTP_GET, handle_get_config);
    reg("/api/config", HTTP_POST, handle_post_config);
    reg("/api/pairing/open", HTTP_POST, handle_pairing_open);
    reg("/api/pairing/clear", HTTP_POST, handle_pairing_clear);
    reg("/api/recognize", HTTP_POST, handle_recognize);
    reg("/api/metadata", HTTP_POST, handle_metadata);
    reg("/api/factory-reset", HTTP_POST, handle_factory_reset);
    reg("/api/reboot", HTTP_POST, handle_reboot);
    reg("/api/ota", HTTP_POST, handle_ota);

    httpd_register_err_handler(s_httpd, HTTPD_404_NOT_FOUND, handle_404);
    ESP_LOGI(TAG, "Web UI & captive portal listening on port 80");
}

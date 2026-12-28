#include <Arduino.h>
#include <ArduinoJson.h>
#include <DNSServer.h>
#include <FS.h>
#include <GxEPD2_7C.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <SPI.h>
#include <WebServer.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <algorithm>
#include <driver/rtc_io.h>
#include <esp_crt_bundle.h>
#include <esp_sleep.h>
#include <time.h>
#include <vector>

#include "board_config.h"
#include "secrets.h"

#if !defined(FRAME_SERVER_URL) || !defined(FRAME_DEVICE_KEY) || !defined(FRAME_SETUP_AP_SSID) || \
    !defined(FRAME_SETUP_AP_PASSWORD)
#error "Configure firmware/include/secrets.h before building"
#endif

extern const uint8_t rootca_crt_bundle_start[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t rootca_crt_bundle_end[] asm("_binary_x509_crt_bundle_end");

namespace {

constexpr uint16_t FRAME_WIDTH = EPD_WIDTH;
constexpr uint16_t FRAME_HEIGHT = EPD_HEIGHT;
constexpr uint16_t FRAME_ROTATION = EPD_ROTATION;
constexpr uint16_t PAGE_HEIGHT = FRAME_HEIGHT / 4;
constexpr size_t FRAME_BYTES = FRAME_WIDTH * FRAME_HEIGHT / 2;
constexpr uint64_t POLL_INTERVAL_US = 15ULL * 60ULL * 1000000ULL;
constexpr uint32_t PORTAL_WINDOW_MS = 10UL * 60UL * 1000UL;
constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS = 20000;
constexpr uint32_t HTTP_TIMEOUT_MS = 10000;
constexpr uint32_t TIME_SYNC_TIMEOUT_MS = 15000;
constexpr uint32_t FRAME_TRANSFER_TIMEOUT_MS = 120000;
constexpr uint32_t MIN_PLAUSIBLE_REFRESH_MS = 8000;
constexpr char FRAME_TEMP_PATH[] = "/frame.tmp";
constexpr char FRAME_READY_PATH[] = "/frame.ready";

struct FrameSettings {
    String wifiSsid;
    String wifiPassword;
    String serverUrl;
    String deviceKey;
};

FrameSettings settings;
WebServer portal(80);
DNSServer dnsServer;
bool portalSaved = false;
uint64_t stagedFingerprint = 0;

GxEPD2_7C<GxEPD2_730c_GDEP073E01, PAGE_HEIGHT> display(
    GxEPD2_730c_GDEP073E01(EPD_CS_PIN, EPD_DC_PIN, EPD_RST_PIN, EPD_BUSY_PIN));

String frameUrl(const String& baseUrl) {
    String base = baseUrl;
    while (base.endsWith("/")) {
        base.remove(base.length() - 1);
    }
    return base + "/v1/frame?width=" + String(FRAME_WIDTH) + "&height=" + String(FRAME_HEIGHT) +
           "&rotation=" + String(FRAME_ROTATION);
}

bool validHttpsUrl(const String& value) {
    if (!value.startsWith("https://") || value.indexOf(' ') >= 0 || value.indexOf('\r') >= 0 ||
        value.indexOf('\n') >= 0 || value.indexOf('?') >= 0 || value.indexOf('#') >= 0) {
        return false;
    }
    const int authorityStart = 8;
    int authorityEnd = value.indexOf('/', authorityStart);
    if (authorityEnd < 0) {
        authorityEnd = value.length();
    }
    const String authority = value.substring(authorityStart, authorityEnd);
    return !authority.isEmpty() && authority.indexOf('@') < 0;
}

bool validWifiSettings(const FrameSettings& candidate) {
    return !candidate.wifiSsid.isEmpty() && candidate.wifiSsid.length() <= 32 &&
           candidate.wifiPassword.length() <= 63 &&
           (candidate.wifiPassword.isEmpty() || candidate.wifiPassword.length() >= 8);
}

bool validDeviceKey(const String& key) {
    if (key.length() < 32 || key.length() > 128) {
        return false;
    }
    for (size_t index = 0; index < key.length(); ++index) {
        const char value = key[index];
        const bool alphaNumeric = (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
                                 (value >= '0' && value <= '9');
        if (!alphaNumeric && value != '-' && value != '_') {
            return false;
        }
    }
    return true;
}

FrameSettings loadSettings() {
    FrameSettings loaded;
    loaded.serverUrl = FRAME_SERVER_URL;
    loaded.deviceKey = FRAME_DEVICE_KEY;

    Preferences preferences;
    if (!preferences.begin("spectra6", true)) {
        return loaded;
    }
    const String serialized = preferences.getString("config", "");
    preferences.end();
    if (serialized.isEmpty()) {
        return loaded;
    }

    JsonDocument document;
    if (deserializeJson(document, serialized)) {
        return loaded;
    }
    loaded.wifiSsid = document["ssid"] | "";
    loaded.wifiPassword = document["wifiPassword"] | "";
    loaded.serverUrl = document["serverUrl"] | FRAME_SERVER_URL;
    loaded.deviceKey = document["deviceKey"] | FRAME_DEVICE_KEY;
    return loaded;
}

bool persistSettings(const FrameSettings& candidate) {
    JsonDocument document;
    document["ssid"] = candidate.wifiSsid;
    document["wifiPassword"] = candidate.wifiPassword;
    document["serverUrl"] = candidate.serverUrl;
    document["deviceKey"] = candidate.deviceKey;
    String serialized;
    if (serializeJson(document, serialized) == 0) {
        return false;
    }

    Preferences preferences;
    if (!preferences.begin("spectra6", false)) {
        return false;
    }
    const size_t written = preferences.putString("config", serialized);
    preferences.end();
    return written == serialized.length();
}

uint64_t savedFrameFingerprint() {
    Preferences preferences;
    if (!preferences.begin("spectra6", true)) {
        return 0;
    }
    const uint64_t value = preferences.getULong64("frameHash", 0);
    preferences.end();
    return value;
}

void persistFrameFingerprint(uint64_t value) {
    Preferences preferences;
    if (!preferences.begin("spectra6", false)) {
        return;
    }
    preferences.putULong64("frameHash", value);
    preferences.end();
}

bool connectWifi(const FrameSettings& candidate, uint32_t timeoutMs) {
    if (!validWifiSettings(candidate)) {
        return false;
    }
    WiFi.mode(WIFI_AP_STA);
    WiFi.begin(candidate.wifiSsid.c_str(), candidate.wifiPassword.c_str());
    const uint32_t started = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - started < timeoutMs) {
        delay(200);
    }
    return WiFi.status() == WL_CONNECTED;
}

bool synchronizeClock() {
    configTime(0, 0, "pool.ntp.org", "time.cloudflare.com");
    const uint32_t started = millis();
    time_t now = 0;
    while (millis() - started < TIME_SYNC_TIMEOUT_MS) {
        time(&now);
        if (now > 1700000000) {
            return true;
        }
        delay(250);
    }
    return false;
}

bool configureRequest(HTTPClient& http, WiFiClientSecure& tls, const FrameSettings& candidate) {
    if (!validHttpsUrl(candidate.serverUrl) || !validDeviceKey(candidate.deviceKey)) {
        return false;
    }
    tls.setCACertBundle(rootca_crt_bundle_start, rootca_crt_bundle_end - rootca_crt_bundle_start);
    http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
    http.setTimeout(HTTP_TIMEOUT_MS);
    const char* responseHeaders[] = {"Content-Type", "X-Frame-Format", "X-Frame-Width", "X-Frame-Height"};
    http.collectHeaders(responseHeaders, 4);
    if (!http.begin(tls, frameUrl(candidate.serverUrl))) {
        return false;
    }
    http.addHeader("Authorization", "Bearer " + candidate.deviceKey);
    http.addHeader("Accept", "application/vnd.spectra6.frame");
    http.addHeader("Accept-Encoding", "identity");
    http.addHeader("X-Frame-Width", String(FRAME_WIDTH));
    http.addHeader("X-Frame-Height", String(FRAME_HEIGHT));
    http.addHeader("X-Frame-Rotation", String(FRAME_ROTATION));
    return true;
}

bool probeEndpoint(const FrameSettings& candidate) {
    if (!synchronizeClock()) {
        return false;
    }
    WiFiClientSecure tls;
    HTTPClient http;
    if (!configureRequest(http, tls, candidate)) {
        return false;
    }
    const int status = http.GET();
    bool valid = status == HTTP_CODE_NO_CONTENT;
    if (status == HTTP_CODE_OK) {
        valid = http.header("Content-Type").startsWith("application/vnd.spectra6.frame") &&
                http.header("X-Frame-Format") == "spectra6-4bpp-v1" &&
                http.header("X-Frame-Width") == String(FRAME_WIDTH) &&
                http.header("X-Frame-Height") == String(FRAME_HEIGHT) &&
                http.getSize() == static_cast<int>(FRAME_BYTES);
    }
    http.end();
    return valid;
}

bool stageFrame(const FrameSettings& candidate, bool forceRefresh = false) {
    Serial.println("Synchronizing clock via NTP...");
    if (!synchronizeClock()) {
        Serial.println("NTP time sync failed; TLS needs a valid clock. Skipping update.");
        return false;
    }
    WiFiClientSecure tls;
    HTTPClient http;
    if (!configureRequest(http, tls, candidate)) {
        Serial.printf("Request setup failed (URL valid: %d, device key valid: %d). URL: %s\n",
                      validHttpsUrl(candidate.serverUrl), validDeviceKey(candidate.deviceKey),
                      candidate.serverUrl.c_str());
        return false;
    }
    Serial.printf("Requesting %s\n", frameUrl(candidate.serverUrl).c_str());
    const int status = http.GET();
    Serial.printf("HTTP status %d (%s); Content-Type='%s' Format='%s' W='%s' H='%s' Size=%d (expected %u)\n",
                  status, status < 0 ? http.errorToString(status).c_str() : "",
                  http.header("Content-Type").c_str(), http.header("X-Frame-Format").c_str(),
                  http.header("X-Frame-Width").c_str(), http.header("X-Frame-Height").c_str(),
                  http.getSize(), FRAME_BYTES);
    if (status == HTTP_CODE_NO_CONTENT) {
        Serial.println("Server returned 204: no tagged image available.");
    }
    if (status != HTTP_CODE_OK ||
        !http.header("Content-Type").startsWith("application/vnd.spectra6.frame") ||
        http.header("X-Frame-Format") != "spectra6-4bpp-v1" ||
        http.header("X-Frame-Width") != String(FRAME_WIDTH) ||
        http.header("X-Frame-Height") != String(FRAME_HEIGHT) ||
        http.getSize() != static_cast<int>(FRAME_BYTES)) {
        http.end();
        return false;
    }

    if (LittleFS.exists(FRAME_TEMP_PATH)) {
        LittleFS.remove(FRAME_TEMP_PATH);
    }
    File staged = LittleFS.open(FRAME_TEMP_PATH, FILE_WRITE);
    if (!staged) {
        Serial.println("Failed to open temporary file for staging.");
        http.end();
        return false;
    }
    Serial.printf("Downloading frame payload (%u bytes)...\n", FRAME_BYTES);
    WiFiClient* stream = http.getStreamPtr();
    uint8_t buffer[512];
    size_t received = 0;
    bool valid = stream != nullptr;
    uint64_t fingerprint = 14695981039346656037ULL;
    const uint32_t transferStarted = millis();
    while (valid && received < FRAME_BYTES) {
        if (millis() - transferStarted > FRAME_TRANSFER_TIMEOUT_MS) {
            Serial.println("Frame transfer timed out.");
            valid = false;
            break;
        }
        const int available = stream->available();
        if (available <= 0) {
            if (!http.connected()) {
                Serial.println("HTTP connection closed before transfer completed.");
                valid = false;
                break;
            }
            delay(1);
            continue;
        }
        const size_t wanted = min(static_cast<size_t>(available), min(sizeof(buffer), FRAME_BYTES - received));
        const size_t count = stream->readBytes(buffer, wanted);
        if (count == 0) {
            Serial.println("Stream read 0 bytes unexpectedly.");
            valid = false;
            break;
        }
        for (size_t index = 0; index < count; ++index) {
            if ((buffer[index] >> 4) > 5 || (buffer[index] & 0x0F) > 5) {
                Serial.printf("Invalid pixel color index encountered at byte %u.\n", received + index);
                valid = false;
                break;
            }
            fingerprint ^= buffer[index];
            fingerprint *= 1099511628211ULL;
        }
        if (!valid || staged.write(buffer, count) != count) {
            Serial.println("Failed writing buffer to LittleFS.");
            valid = false;
            break;
        }
        received += count;
    }
    staged.flush();
    valid = valid && received == FRAME_BYTES && staged.size() == FRAME_BYTES;
    staged.close();
    http.end();

    if (!valid) {
        Serial.printf("Frame download invalid. Received %u / %u bytes.\n", received, FRAME_BYTES);
        LittleFS.remove(FRAME_TEMP_PATH);
        return false;
    }
    Serial.printf("Downloaded %u bytes successfully. Fingerprint: 0x%016llX\n", received, fingerprint);
    if (!forceRefresh && fingerprint == savedFrameFingerprint()) {
        Serial.println("Frame content unchanged (fingerprint matches saved image). Skipping refresh.");
        LittleFS.remove(FRAME_TEMP_PATH);
        return false;
    }
    if (forceRefresh && fingerprint == savedFrameFingerprint()) {
        Serial.println("Fingerprint matches saved image, but forcing display refresh on startup/reset.");
    }
    if (LittleFS.exists(FRAME_READY_PATH)) {
        LittleFS.remove(FRAME_READY_PATH);
    }
    if (!LittleFS.rename(FRAME_TEMP_PATH, FRAME_READY_PATH)) {
        Serial.println("Failed to rename staged frame to ready path.");
        LittleFS.remove(FRAME_TEMP_PATH);
        return false;
    }
    stagedFingerprint = fingerprint;
    Serial.println("Frame staged and ready to render.");
    return true;
}

uint16_t panelColor(uint8_t index) {
    switch (index) {
        case 0:
            return GxEPD_WHITE;
        case 1:
            return GxEPD_BLACK;
        case 2:
            return GxEPD_RED;
        case 3:
            return GxEPD_YELLOW;
        case 4:
            return GxEPD_GREEN;
        case 5:
            return GxEPD_BLUE;
        default:
            return GxEPD_WHITE;
    }
}

bool renderStagedFrame() {
    File frame = LittleFS.open(FRAME_READY_PATH, FILE_READ);
    if (!frame || frame.size() != FRAME_BYTES) {
        Serial.printf("Ready frame file invalid or missing. Size: %u / %u\n", frame ? frame.size() : 0, FRAME_BYTES);
        if (frame) {
            frame.close();
        }
        return false;
    }

    Serial.println("Initializing e-Paper display...");
    pinMode(EPD_BUSY_PIN, INPUT);
    pinMode(EPD_RST_PIN, OUTPUT);
    pinMode(EPD_DC_PIN, OUTPUT);
    pinMode(EPD_CS_PIN, OUTPUT);
    digitalWrite(EPD_CS_PIN, HIGH);
    digitalWrite(EPD_DC_PIN, HIGH);
    digitalWrite(EPD_RST_PIN, HIGH);

    Serial.printf("Pins CS=%d DC=%d RST=%d BUSY=%d SCK=%d MOSI=%d; BUSY level before init: %d\n", EPD_CS_PIN,
                  EPD_DC_PIN, EPD_RST_PIN, EPD_BUSY_PIN, EPD_SCK_PIN, EPD_MOSI_PIN, digitalRead(EPD_BUSY_PIN));
    SPI.begin(EPD_SCK_PIN, -1, EPD_MOSI_PIN, EPD_CS_PIN);
    display.init(115200);
    Serial.printf("BUSY level after init: %d\n", digitalRead(EPD_BUSY_PIN));
    display.setFullWindow();
    display.firstPage();
    uint16_t pageTop = 0;
    uint8_t row[FRAME_WIDTH / 2];
    bool valid = true;
    Serial.println("Rendering frame to display (this may take 20-35 seconds)...");
    const uint32_t renderStarted = millis();
    do {
        for (uint16_t y = pageTop; y < pageTop + PAGE_HEIGHT && y < FRAME_HEIGHT; ++y) {
            if (!frame.seek(static_cast<uint32_t>(y) * sizeof(row)) || frame.read(row, sizeof(row)) != sizeof(row)) {
                Serial.printf("File read error at row %u.\n", y);
                valid = false;
                break;
            }
            for (uint16_t x = 0; x < FRAME_WIDTH; ++x) {
                const uint8_t packed = row[x / 2];
                const uint8_t index = (x % 2 == 0) ? packed >> 4 : packed & 0x0F;
                if (index > 5) {
                    valid = false;
                    break;
                }
                display.drawPixel(x, y, panelColor(index));
            }
            if (!valid) {
                break;
            }
        }
        pageTop += PAGE_HEIGHT;
    } while (valid && display.nextPage());
    const uint32_t renderMs = millis() - renderStarted;
    Serial.printf("Render + refresh took %lu ms.\n", static_cast<unsigned long>(renderMs));
    frame.close();
    display.powerOff();
    LittleFS.remove(FRAME_READY_PATH);
    // A real Spectra 6 full refresh holds BUSY for 15+ seconds; finishing much faster means the
    // panel never started refreshing (no SPI traffic reaching it, or BUSY not wired to the panel).
    if (valid && renderMs < MIN_PLAUSIBLE_REFRESH_MS) {
        Serial.println("Panel did not report BUSY during refresh; treating update as failed (check wiring/pins).");
        return false;
    }
    if (valid && pageTop >= FRAME_HEIGHT) {
        Serial.println("Display update complete.");
        return true;
    }
    Serial.println("Display update failed or was aborted.");
    return false;
}

String htmlEscape(String value) {
    value.replace("&", "&amp;");
    value.replace("<", "&lt;");
    value.replace(">", "&gt;");
    value.replace("\"", "&quot;");
    value.replace("'", "&#39;");
    return value;
}

void handleScan() {
    int16_t n = WiFi.scanNetworks(false, false, false, 300);
    String json = "[";
    if (n > 0) {
        struct ScannedNet {
            String ssid;
            int32_t rssi;
            bool secure;
        };
        std::vector<ScannedNet> list;
        for (int16_t i = 0; i < n; ++i) {
            String ssid = WiFi.SSID(i);
            if (ssid.isEmpty()) {
                continue;
            }
            int32_t rssi = WiFi.RSSI(i);
            bool secure = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
            bool exists = false;
            for (auto& item : list) {
                if (item.ssid == ssid) {
                    if (rssi > item.rssi) {
                        item.rssi = rssi;
                    }
                    exists = true;
                    break;
                }
            }
            if (!exists) {
                list.push_back({ssid, rssi, secure});
            }
        }
        std::sort(list.begin(), list.end(), [](const ScannedNet& a, const ScannedNet& b) {
            return a.rssi > b.rssi;
        });
        for (size_t i = 0; i < list.size(); ++i) {
            if (i > 0) {
                json += ",";
            }
            json += "{\"ssid\":\"";
            String esc = list[i].ssid;
            esc.replace("\\", "\\\\");
            esc.replace("\"", "\\\"");
            json += esc;
            json += "\",\"rssi\":";
            json += String(list[i].rssi);
            json += ",\"secure\":";
            json += (list[i].secure ? "true" : "false");
            json += "}";
        }
    }
    json += "]";
    WiFi.scanDelete();
    portal.sendHeader("Cache-Control", "no-store");
    portal.send(200, "application/json; charset=utf-8", json);
}

void sendPortalPage(const String& message = "") {
    String page = R"HTML(<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Spectra 6 Frame Setup</title>
<style>
:root{
  --bg:#0f172a;--card:#1e293b;--text:#f8fafc;--muted:#94a3b8;--border:#334155;
  --primary:#3b82f6;--primary-hover:#2563eb;--input-bg:#0f172a;--radius:12px;
}
@media(prefers-color-scheme:light){
  :root{
    --bg:#f1f5f9;--card:#ffffff;--text:#0f172a;--muted:#64748b;--border:#cbd5e1;
    --primary:#2563eb;--primary-hover:#1d4ed8;--input-bg:#f8fafc;
  }
}
*{box-sizing:border-box;margin:0;padding:0;}
body{
  font-family:system-ui,-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;
  background:var(--bg);color:var(--text);padding:24px 16px;display:flex;justify-content:center;
  align-items:center;min-height:100vh;
}
.card{
  width:100%;max-width:440px;background:var(--card);border-radius:var(--radius);
  padding:28px;border:1px solid var(--border);box-shadow:0 10px 25px -5px rgba(0,0,0,0.2);
}
.header{margin-bottom:22px;text-align:center;}
.header h1{font-size:22px;font-weight:700;margin-bottom:6px;}
.header p{color:var(--muted);font-size:13px;}
.group{margin-bottom:16px;}
label{display:block;font-size:13px;font-weight:600;margin-bottom:6px;}
input,select{
  width:100%;padding:10px 12px;border:1px solid var(--border);border-radius:8px;
  font-size:14px;background:var(--input-bg);color:var(--text);outline:none;
  transition:border-color .15s,box-shadow .15s;
}
input:focus,select:focus{
  border-color:var(--primary);box-shadow:0 0 0 3px rgba(59,130,246,0.25);
}
.picker-row{display:flex;gap:8px;margin-bottom:8px;}
.picker-row select{flex:1;}
.btn-scan{
  background:var(--input-bg);border:1px solid var(--border);color:var(--text);
  padding:10px 14px;border-radius:8px;font-weight:600;cursor:pointer;white-space:nowrap;
  font-size:13px;transition:background .15s;
}
.btn-scan:hover{background:var(--border);}
.btn-primary{
  width:100%;background:var(--primary);color:#fff;padding:12px;border:none;
  border-radius:8px;font-size:15px;font-weight:600;cursor:pointer;margin-top:8px;
  transition:background .15s,opacity .15s;
}
.btn-primary:hover{background:var(--primary-hover);}
.btn-primary:disabled{opacity:0.6;cursor:not-allowed;}
.note{
  font-size:12px;color:var(--muted);line-height:1.5;margin-top:20px;padding-top:16px;
  border-top:1px solid var(--border);
}
.alert{
  background:rgba(239,68,68,0.15);border:1px solid #ef4444;color:#ef4444;
  padding:12px;border-radius:8px;font-size:13px;margin-bottom:18px;display:none;
}
.success{
  background:rgba(34,197,94,0.15);border:1px solid #22c55e;color:#22c55e;
  padding:12px;border-radius:8px;font-size:13px;margin-bottom:18px;display:none;
}
</style></head><body>
<div class="card">
<div class="header">
<h1>Spectra 6 Frame Setup</h1>
<p>Configure Wi-Fi &amp; Nextcloud connection</p>
</div>
<div id="alert" class="alert"></div>
<div id="success" class="success"></div>
<form id="setup_form" method="post" action="/save">
<div class="group">
<label for="wifi_select">Available 2.4 GHz Networks</label>
<div class="picker-row">
<select id="wifi_select" onchange="selectNetwork(this.value)">
<option value="">Scanning for networks...</option>
</select>
<button type="button" id="scan_btn" class="btn-scan" onclick="scanNetworks()">↻ Scan</button>
</div>
</div>
<div class="group">
<label for="ssid">Home Wi-Fi Name (SSID)</label>
<input id="ssid" name="ssid" maxlength="32" required placeholder="Enter network name" value=")HTML";
    page += htmlEscape(settings.wifiSsid);
    page += R"HTML("></div>
<div class="group">
<label for="wifi_password">Home Wi-Fi Password</label>
<input id="wifi_password" name="wifi_password" type="password" autocomplete="new-password" placeholder="Leave blank for saved or open network">
</div>
<div class="group">
<label for="server_url">Service URL</label>
<input id="server_url" name="server_url" type="url" required placeholder="https://spectra6.example.com" value=")HTML";
    page += htmlEscape(settings.serverUrl);
    page += R"HTML("></div>
<div class="group">
<label for="device_key">Device Bearer Key</label>
<input id="device_key" name="device_key" type="password" autocomplete="new-password" placeholder="Leave blank to keep saved key">
</div>
<button type="submit" id="save_btn" class="btn-primary">Validate and Save</button>
</form>
<p class="note">Connects to 2.4 GHz Wi-Fi only. Leaving the device key blank keeps the currently stored key. Leaving the password blank retains the existing password for the same network.</p>
</div>
<script>
async function scanNetworks(){
  const sel=document.getElementById('wifi_select');
  const btn=document.getElementById('scan_btn');
  sel.disabled=true;btn.disabled=true;btn.textContent='...';
  sel.innerHTML='<option value="">Scanning networks...</option>';
  try{
    const res=await fetch('/scan');
    const nets=await res.json();
    sel.innerHTML='<option value="">-- Select a nearby network --</option>';
    if(!nets.length){
      sel.innerHTML='<option value="">No 2.4 GHz networks found</option>';
    }else{
      nets.forEach(n=>{
        const opt=document.createElement('option');
        opt.value=n.ssid;
        opt.textContent=n.ssid+' ('+n.rssi+' dBm'+(n.secure?' 🔒':'')+')';
        sel.appendChild(opt);
      });
    }
  }catch(e){
    sel.innerHTML='<option value="">Scan failed (click Scan to retry)</option>';
  }finally{
    sel.disabled=false;btn.disabled=false;btn.textContent='↻ Scan';
  }
}
function selectNetwork(val){
  if(val){
    document.getElementById('ssid').value=val;
    document.getElementById('wifi_password').focus();
  }
}
document.getElementById('setup_form').addEventListener('submit',async function(e){
  e.preventDefault();
  const alert=document.getElementById('alert');
  const success=document.getElementById('success');
  const btn=document.getElementById('save_btn');
  alert.style.display='none';
  success.style.display='none';
  btn.disabled=true;
  btn.textContent='Validating & Saving...';
  try{
    const res=await fetch('/save',{method:'POST',body:new URLSearchParams(new FormData(this))});
    const txt=await res.text();
    if(res.ok){
      success.textContent=txt||'Settings saved successfully! The frame is now connecting to fetch photos.';
      success.style.display='block';
      btn.textContent='Saved ✓';
    }else{
      alert.textContent=txt||'Failed to validate and save settings.';
      alert.style.display='block';
      btn.disabled=false;
      btn.textContent='Validate and Save';
    }
  }catch(err){
    alert.textContent='Connection error. Please try again.';
    alert.style.display='block';
    btn.disabled=false;
    btn.textContent='Validate and Save';
  }
});
window.addEventListener('DOMContentLoaded',scanNetworks);
</script>
</body></html>)HTML";

    portal.sendHeader("Cache-Control", "no-store");
    portal.send(200, "text/html; charset=utf-8", page);
}

void handleSave() {
    FrameSettings candidate = settings;
    const String requestedSsid = portal.arg("ssid");
    if (!requestedSsid.isEmpty()) {
        candidate.wifiSsid = requestedSsid;
    }
    const String requestedPassword = portal.arg("wifi_password");
    if (!requestedPassword.isEmpty()) {
        candidate.wifiPassword = requestedPassword;
    } else if (candidate.wifiSsid != settings.wifiSsid) {
        candidate.wifiPassword = "";
    }
    const String requestedUrl = portal.arg("server_url");
    if (!requestedUrl.isEmpty()) {
        candidate.serverUrl = requestedUrl;
    }
    const String requestedKey = portal.arg("device_key");
    if (!requestedKey.isEmpty()) {
        candidate.deviceKey = requestedKey;
    }

    if (!validWifiSettings(candidate) || !validHttpsUrl(candidate.serverUrl) || !validDeviceKey(candidate.deviceKey)) {
        portal.send(400, "text/plain; charset=utf-8", "Enter valid Wi-Fi details, HTTPS URL, and device key.");
        return;
    }
    if (!connectWifi(candidate, WIFI_CONNECT_TIMEOUT_MS)) {
        portal.send(400, "text/plain; charset=utf-8", "Could not connect to that Wi-Fi network. Settings were not saved.");
        return;
    }
    if (!probeEndpoint(candidate)) {
        portal.send(400, "text/plain; charset=utf-8", "Could not validate the HTTPS service and key. Settings were not saved.");
        return;
    }
    if (!persistSettings(candidate)) {
        portal.send(500, "text/plain; charset=utf-8", "Could not save settings. Existing settings were retained.");
        return;
    }
    settings = candidate;
    portalSaved = true;
    portal.send(200, "text/plain; charset=utf-8", "Settings saved. The frame will check for a photo now.");
}

void startSetupPortal() {
    if (strlen(FRAME_SETUP_AP_SSID) == 0 || strlen(FRAME_SETUP_AP_SSID) > 32 ||
        strlen(FRAME_SETUP_AP_PASSWORD) < 8 || strlen(FRAME_SETUP_AP_PASSWORD) > 63) {
        Serial.println("Invalid setup AP credentials in secrets.h.");
        return;
    }
    Serial.printf("Starting setup portal AP '%s'...\n", FRAME_SETUP_AP_SSID);
    portalSaved = false;
    WiFi.mode(WIFI_AP_STA);
    if (!WiFi.softAP(FRAME_SETUP_AP_SSID, FRAME_SETUP_AP_PASSWORD)) {
        Serial.println("Failed to start SoftAP.");
        return;
    }
    Serial.printf("Setup portal active at http://%s/\n", WiFi.softAPIP().toString().c_str());
    dnsServer.start(53, "*", WiFi.softAPIP());
    portal.on("/", HTTP_GET, []() { sendPortalPage(); });
    portal.on("/scan", HTTP_GET, handleScan);
    portal.on("/save", HTTP_POST, handleSave);
    portal.onNotFound([]() {
        portal.sendHeader("Location", "http://192.168.4.1/");
        portal.send(302, "text/plain", "Open the frame setup page.");
    });
    portal.begin();

    const uint32_t started = millis();
    while (!portalSaved && millis() - started < PORTAL_WINDOW_MS) {
        dnsServer.processNextRequest();
        portal.handleClient();
        delay(2);
    }
    portal.stop();
    dnsServer.stop();
    WiFi.softAPdisconnect(true);
}

bool configureButtonWake() {
    const gpio_num_t button = static_cast<gpio_num_t>(SETUP_BUTTON_PIN);
    if (!rtc_gpio_is_valid_gpio(button)) {
        return false;
    }
    rtc_gpio_init(button);
    rtc_gpio_set_direction(button, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pullup_en(button);
    rtc_gpio_pulldown_dis(button);
    return esp_sleep_enable_ext0_wakeup(button, 0) == ESP_OK;
}

void sleepFrame(bool pollTimer) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    if (!configureButtonWake()) {
        Serial.println("Using awake button polling because the configured GPIO cannot wake deep sleep.");
        pinMode(SETUP_BUTTON_PIN, INPUT_PULLUP);
        const uint32_t started = millis();
        while (!pollTimer || millis() - started < POLL_INTERVAL_US / 1000ULL) {
            if (digitalRead(SETUP_BUTTON_PIN) == LOW) {
                delay(80);
                ESP.restart();
            }
            delay(50);
        }
        ESP.restart();
    }
    if (pollTimer) {
        Serial.printf("Entering deep sleep for %llu seconds...\n", POLL_INTERVAL_US / 1000000ULL);
        esp_sleep_enable_timer_wakeup(POLL_INTERVAL_US);
    } else {
        Serial.println("Entering deep sleep until setup button is pressed...");
    }
    Serial.flush();
    esp_deep_sleep_start();
}

}  // namespace

void setup() {
    Serial.begin(115200);
    Serial.println("\n--- Spectra 6 Frame Starting ---");
    settings = loadSettings();
    if (!LittleFS.begin(true)) {
        Serial.println("LittleFS unavailable; keeping the current display image.");
        sleepFrame(!settings.wifiSsid.isEmpty());
    }

    pinMode(SETUP_BUTTON_PIN, INPUT_PULLUP);
    const esp_sleep_wakeup_cause_t wakeCause = esp_sleep_get_wakeup_cause();
    const bool buttonWake = wakeCause == ESP_SLEEP_WAKEUP_EXT0 || digitalRead(SETUP_BUTTON_PIN) == LOW;
    if (buttonWake || settings.wifiSsid.isEmpty()) {
        startSetupPortal();
    }
    if (settings.wifiSsid.isEmpty()) {
        Serial.println("No Wi-Fi credentials configured; going to sleep.");
        sleepFrame(false);
    }
    Serial.printf("Connecting to Wi-Fi '%s'...\n", settings.wifiSsid.c_str());
    if (!connectWifi(settings, WIFI_CONNECT_TIMEOUT_MS)) {
        Serial.println("Wi-Fi connection failed; going to sleep.");
        sleepFrame(true);
    }
    Serial.println("Wi-Fi connected successfully.");
    const bool isTimerWake = (wakeCause == ESP_SLEEP_WAKEUP_TIMER);
    const bool forceRefresh = !isTimerWake || portalSaved;
    if (stageFrame(settings, forceRefresh)) {
        if (renderStagedFrame()) {
            persistFrameFingerprint(stagedFingerprint);
        }
    }
    sleepFrame(true);
}

void loop() {}
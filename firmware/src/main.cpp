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
#include <driver/rtc_io.h>
#include <esp_crt_bundle.h>
#include <esp_sleep.h>
#include <time.h>

#include "board_config.h"
#include "secrets.h"

#if !defined(FRAME_SERVER_URL) || !defined(FRAME_DEVICE_KEY) || !defined(FRAME_SETUP_AP_SSID) || \
    !defined(FRAME_SETUP_AP_PASSWORD)
#error "Configure firmware/include/secrets.h before building"
#endif

extern const uint8_t rootca_crt_bundle_start[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t rootca_crt_bundle_end[] asm("_binary_x509_crt_bundle_end");

namespace {

constexpr uint16_t FRAME_WIDTH = 800;
constexpr uint16_t FRAME_HEIGHT = 480;
constexpr uint16_t PAGE_HEIGHT = FRAME_HEIGHT / 4;
constexpr size_t FRAME_BYTES = FRAME_WIDTH * FRAME_HEIGHT / 2;
constexpr uint64_t POLL_INTERVAL_US = 15ULL * 60ULL * 1000000ULL;
constexpr uint32_t PORTAL_WINDOW_MS = 10UL * 60UL * 1000UL;
constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS = 20000;
constexpr uint32_t HTTP_TIMEOUT_MS = 10000;
constexpr uint32_t TIME_SYNC_TIMEOUT_MS = 15000;
constexpr uint32_t FRAME_TRANSFER_TIMEOUT_MS = 120000;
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
    return base + "/v1/frame";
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
                http.header("X-Frame-Width") == "800" && http.header("X-Frame-Height") == "480" &&
                http.getSize() == static_cast<int>(FRAME_BYTES);
    }
    http.end();
    return valid;
}

bool stageFrame(const FrameSettings& candidate) {
    if (!synchronizeClock()) {
        return false;
    }
    WiFiClientSecure tls;
    HTTPClient http;
    if (!configureRequest(http, tls, candidate)) {
        return false;
    }
    const int status = http.GET();
    if (status != HTTP_CODE_OK ||
        !http.header("Content-Type").startsWith("application/vnd.spectra6.frame") ||
        http.header("X-Frame-Format") != "spectra6-4bpp-v1" ||
        http.header("X-Frame-Width") != "800" || http.header("X-Frame-Height") != "480" ||
        http.getSize() != static_cast<int>(FRAME_BYTES)) {
        http.end();
        return false;
    }

    LittleFS.remove(FRAME_TEMP_PATH);
    File staged = LittleFS.open(FRAME_TEMP_PATH, FILE_WRITE);
    if (!staged) {
        http.end();
        return false;
    }
    WiFiClient* stream = http.getStreamPtr();
    uint8_t buffer[512];
    size_t received = 0;
    bool valid = stream != nullptr;
    uint64_t fingerprint = 14695981039346656037ULL;
    const uint32_t transferStarted = millis();
    while (valid && received < FRAME_BYTES) {
        if (millis() - transferStarted > FRAME_TRANSFER_TIMEOUT_MS) {
            valid = false;
            break;
        }
        const int available = stream->available();
        if (available <= 0) {
            if (!http.connected()) {
                valid = false;
                break;
            }
            delay(1);
            continue;
        }
        const size_t wanted = min(static_cast<size_t>(available), min(sizeof(buffer), FRAME_BYTES - received));
        const size_t count = stream->readBytes(buffer, wanted);
        if (count == 0) {
            valid = false;
            break;
        }
        for (size_t index = 0; index < count; ++index) {
            if ((buffer[index] >> 4) > 5 || (buffer[index] & 0x0F) > 5) {
                valid = false;
                break;
            }
            fingerprint ^= buffer[index];
            fingerprint *= 1099511628211ULL;
        }
        if (!valid || staged.write(buffer, count) != count) {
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
        LittleFS.remove(FRAME_TEMP_PATH);
        return false;
    }
    if (fingerprint == savedFrameFingerprint()) {
        LittleFS.remove(FRAME_TEMP_PATH);
        return false;
    }
    LittleFS.remove(FRAME_READY_PATH);
    if (!LittleFS.rename(FRAME_TEMP_PATH, FRAME_READY_PATH)) {
        LittleFS.remove(FRAME_TEMP_PATH);
        return false;
    }
    stagedFingerprint = fingerprint;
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
        if (frame) {
            frame.close();
        }
        return false;
    }

    SPI.begin(EPD_SCK_PIN, -1, EPD_MOSI_PIN, EPD_CS_PIN);
    display.init(0);
    display.setFullWindow();
    display.firstPage();
    uint16_t pageTop = 0;
    uint8_t row[FRAME_WIDTH / 2];
    bool valid = true;
    do {
        for (uint16_t y = pageTop; y < pageTop + PAGE_HEIGHT && y < FRAME_HEIGHT; ++y) {
            if (!frame.seek(static_cast<uint32_t>(y) * sizeof(row)) || frame.read(row, sizeof(row)) != sizeof(row)) {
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
    frame.close();
    display.powerOff();
    LittleFS.remove(FRAME_READY_PATH);
    return valid && pageTop >= FRAME_HEIGHT;
}

String htmlEscape(String value) {
    value.replace("&", "&amp;");
    value.replace("<", "&lt;");
    value.replace(">", "&gt;");
    value.replace("\"", "&quot;");
    value.replace("'", "&#39;");
    return value;
}

void sendPortalPage(const String& message = "") {
    String page = "<!doctype html><html><meta name='viewport' content='width=device-width'>";
    page += "<title>Photo frame setup</title><h1>Photo frame setup</h1>";
    if (!message.isEmpty()) {
        page += "<p>" + htmlEscape(message) + "</p>";
    }
    page += "<form method='post' action='/save'>";
    page += "<label>Home Wi-Fi name <input name='ssid' maxlength='32' value='" + htmlEscape(settings.wifiSsid) +
            "' required></label><br>";
    page += "<label>Home Wi-Fi password <input name='wifi_password' type='password' autocomplete='new-password'></label><br>";
    page += "<label>Service URL <input name='server_url' type='url' value='" + htmlEscape(settings.serverUrl) +
            "' required></label><br>";
    page += "<label>Device key <input name='device_key' type='password' autocomplete='new-password' "
            "placeholder='Leave blank to keep the saved key'></label><br>";
    page += "<button type='submit'>Validate and save</button></form>";
    page += "<p>Use 2.4 GHz Wi-Fi. Blank key keeps the saved key. Blank Wi-Fi password keeps the saved password for the same network; for a new network it means an open network.</p></html>";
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
        esp_sleep_enable_timer_wakeup(POLL_INTERVAL_US);
    }
    esp_deep_sleep_start();
}

}  // namespace

void setup() {
    Serial.begin(115200);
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
        sleepFrame(false);
    }
    if (!connectWifi(settings, WIFI_CONNECT_TIMEOUT_MS)) {
        sleepFrame(true);
    }
    if (stageFrame(settings) && renderStagedFrame()) {
        persistFrameFingerprint(stagedFingerprint);
    }
    sleepFrame(true);
}

void loop() {}
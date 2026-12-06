#include "wifi_manager.h"
#include "config_manager.h"

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <string.h>

namespace WifiManager {

namespace {

constexpr uint32_t PORTAL_TIMEOUT_MS = 300000UL;  // Auto-close after 5 minutes
constexpr uint32_t CONNECT_ATTEMPT_TIMEOUT_MS = 12000UL;

AppConfig* s_cfg = nullptr;
WebServer* s_server = nullptr;
DNSServer* s_dns = nullptr;

bool s_portalActive = false;
bool s_stopRequested = false;
uint32_t s_stopRequestedMs = 0;
bool s_configChanged = false;
uint32_t s_portalLastActivityMs = 0;

char s_apSsid[32] = "CardputerSTT-Setup";
char s_apPass[16] = "";
char s_apIp[20] = "192.168.4.1";
char s_staIp[20] = "";
char s_staSsid[33] = "";

size_t s_slotIndex = 0;
size_t s_lastGoodSlot = 0;
bool s_hasLastGoodSlot = false;
bool s_connecting = false;
uint32_t s_connectStartMs = 0;
uint32_t s_nextRetryMs = 0;
uint32_t s_backoffMs = 2000;

void copyField(char* dst, size_t dstSize, const String& src) {
    if (!dst || dstSize == 0) return;
    strncpy(dst, src.c_str(), dstSize - 1);
    dst[dstSize - 1] = '\0';
}

String htmlEscape(const char* s) {
    String out;
    if (!s) return out;
    while (*s) {
        switch (*s) {
            case '&': out += F("&amp;"); break;
            case '<': out += F("&lt;"); break;
            case '>': out += F("&gt;"); break;
            case '"': out += F("&quot;"); break;
            case '\'': out += F("&#39;"); break;
            default: out += *s; break;
        }
        ++s;
    }
    return out;
}

void generateRandomApPassword() {
    static constexpr const char ALPHABET[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    constexpr size_t N = sizeof(ALPHABET) - 1;
    for (int i = 0; i < 8; ++i) {
        s_apPass[i] = ALPHABET[esp_random() % N];
    }
    s_apPass[8] = '\0';
}

bool pickNextConfiguredSlot(size_t& outIdx) {
    if (!s_cfg) return false;
    if (s_hasLastGoodSlot && s_cfg->wifi[s_lastGoodSlot].ssid[0] != '\0') {
        outIdx = s_lastGoodSlot;
        s_hasLastGoodSlot = false;  // Only prioritize once per drop; rotate if it fails
        s_slotIndex = (outIdx + 1) % MAX_WIFI_SLOTS;
        return true;
    }
    for (size_t offset = 0; offset < MAX_WIFI_SLOTS; ++offset) {
        size_t idx = (s_slotIndex + offset) % MAX_WIFI_SLOTS;
        if (s_cfg->wifi[idx].ssid[0] != '\0') {
            outIdx = idx;
            s_slotIndex = (idx + 1) % MAX_WIFI_SLOTS;
            return true;
        }
    }
    return false;
}

void beginStaAttempt() {
    if (!s_cfg || s_portalActive) return;
    size_t idx = 0;
    if (!pickNextConfiguredSlot(idx)) {
        return;
    }

    WiFi.mode(WIFI_STA);
    // Modem sleep is required for reliable BLE + Wi-Fi coexistence on ESP32-S3
    WiFi.setSleep(true);
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    WiFi.setAutoReconnect(false);

    Serial.printf("[WIFI] Connecting to slot %u SSID='%s'...\n",
                  static_cast<unsigned>(idx), s_cfg->wifi[idx].ssid);
    WiFi.begin(s_cfg->wifi[idx].ssid, s_cfg->wifi[idx].password);
    strncpy(s_staSsid, s_cfg->wifi[idx].ssid, sizeof(s_staSsid) - 1);
    s_staSsid[sizeof(s_staSsid) - 1] = '\0';
    s_lastGoodSlot = idx;
    s_connecting = true;
    s_connectStartMs = millis();
}

void handlePortalRoot() {
    s_portalLastActivityMs = millis();
    if (!s_cfg || !s_server) return;

    String html;
    html.reserve(5200);
    html += F("<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
              "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
              "<title>Cardputer ADV AI Dictation</title>"
              "<style>body{font-family:sans-serif;max-width:520px;margin:16px auto;padding:0 12px;background:#111;color:#eee}"
              "h2{color:#4df}label{display:block;margin-top:10px;font-size:13px;color:#bbb}"
              "input,select{width:100%;padding:7px;margin-top:3px;box-sizing:border-box;background:#222;color:#fff;border:1px solid #444;border-radius:4px}"
              "button{margin-top:16px;padding:10px 18px;background:#09a;color:#fff;border:0;border-radius:4px;font-size:15px;cursor:pointer}"
              ".note{font-size:12px;color:#fa6;margin-top:8px}</style></head><body>"
              "<h2>Cardputer ADV AI Dictation Setup</h2>"
              "<form method=\"POST\" action=\"/save\">");

    for (size_t i = 0; i < MAX_WIFI_SLOTS; ++i) {
        html += F("<label>Wi-Fi SSID ");
        html += String(i + 1);
        html += F("</label><input name=\"s");
        html += String(i);
        html += F("\" value=\"");
        html += htmlEscape(s_cfg->wifi[i].ssid);
        html += F("\"><label>Wi-Fi Password ");
        html += String(i + 1);
        html += F(" (leave blank to keep)</label><input type=\"password\" name=\"p");
        html += String(i);
        html += F("\" placeholder=\"");
        html += (s_cfg->wifi[i].password[0] ? F("saved") : F("empty"));
        html += F("\">");
    }

    html += F("<label>Google API Key / OAuth or Ephemeral Token (leave blank to keep)</label>"
              "<input type=\"password\" name=\"api_key\" placeholder=\"");
    html += (s_cfg->apiKey[0] ? F("configured") : F("enter key"));
    html += F("\">");

    html += F("<label>Auth Mode</label><select name=\"auth_mode\">"
              "<option value=\"0\"");
    if (s_cfg->authMode == 0) html += F(" selected");
    html += F(">Developer API Key (?key=)</option><option value=\"1\"");
    if (s_cfg->authMode == 1) html += F(" selected");
    html += F(">Header (x-goog-api-key)</option><option value=\"2\"");
    if (s_cfg->authMode == 2) html += F(" selected");
    html += F(">Google Cloud OAuth (Bearer)</option><option value=\"3\"");
    if (s_cfg->authMode == 3) html += F(" selected");
    html += F(">Gemini Ephemeral Token (Token)</option></select>");

    html += F("<label>WebSocket Endpoint (*.googleapis.com only)</label><input name=\"ws_ep\" value=\"");
    html += htmlEscape(s_cfg->wsEndpoint);
    html += F("\"><label>Transcribe Live Model (e.g. gemini-3.5-transcribe-live)</label><input name=\"tx_model\" value=\"");
    html += htmlEscape(s_cfg->transcribeModel);
    html += F("\"><label>REST Endpoint (*.googleapis.com only)</label><input name=\"rest_ep\" value=\"");
    html += htmlEscape(s_cfg->restEndpoint);
    html += F("\"><label>Translation Text Model (e.g. gemini-3.5-flash-lite)</label><input name=\"tr_model\" value=\"");
    html += htmlEscape(s_cfg->translateModel);
    html += F("\"><label>Custom Vocabulary (comma-separated)</label><input name=\"vocab\" value=\"");
    html += htmlEscape(s_cfg->customVocab);
    html += F("\">");

    html += F("<label>Dictation Mode</label><select name=\"dict_mode\"><option value=\"0\"");
    if (s_cfg->dictationMode == 0) html += F(" selected");
    html += F(">English SMART Dictation</option><option value=\"1\"");
    if (s_cfg->dictationMode == 1) html += F(" selected");
    html += F(">Mandarin -> English Translation</option></select>");

    html += F("<label>HID Typing Delay (ms, 4-80)</label><input type=\"number\" name=\"type_ms\" value=\"");
    html += String(s_cfg->typingDelayMs);
    html += F("\"><label>Push-to-Talk Trigger</label><select name=\"ptt_btn\"><option value=\"0\"");
    if (s_cfg->pttButton == 0) html += F(" selected");
    html += F(">Fn+Space and G0 (Default)</option><option value=\"1\"");
    if (s_cfg->pttButton == 1) html += F(" selected");
    html += F(">Fn+Space Only</option></select>");

    html += F("<label>Transcript Newlines</label><select name=\"nl_mode\"><option value=\"0\"");
    if (s_cfg->newlineMode == 0) html += F(" selected");
    html += F(">Space (Safe default, never submits)</option><option value=\"1\"");
    if (s_cfg->newlineMode == 1) html += F(" selected");
    html += F(">Shift+Enter (Soft line break)</option><option value=\"2\"");
    if (s_cfg->newlineMode == 2) html += F(" selected");
    html += F(">Literal Enter</option></select>");

    html += F("<label>Display Timeout (sec, 0=never)</label><input type=\"number\" name=\"disp_to\" value=\"");
    html += String(s_cfg->displayTimeoutSec);
    html += F("\"><label>Max Recording Duration (sec, 10-300)</label><input type=\"number\" name=\"max_rec\" value=\"");
    html += String(s_cfg->maxRecordSec);
    html += F("\"><label>Idle API Session Timeout (sec, 15-540)</label><input type=\"number\" name=\"idle_to\" value=\"");
    html += String(s_cfg->idleSessionTimeoutSec);
    html += F("\"><label>Serial Transcript Logging</label><select name=\"log_tx\"><option value=\"0\"");
    if (s_cfg->logTranscripts == 0) html += F(" selected");
    html += F(">Disabled (Default)</option><option value=\"1\"");
    if (s_cfg->logTranscripts == 1) html += F(" selected");
    html += F(">Enabled (Debug)</option></select>");

    html += F("<button type=\"submit\">Save &amp; Close Portal</button>"
              "<p class=\"note\">Credentials are stored in ESP32 NVS flash (unencrypted unless Flash Encryption is enabled). "
              "Changing an endpoint requires re-entering the API key. This temporary WPA2 AP closes automatically after save or 5 min inactivity.</p>"
              "</form></body></html>");

    s_server->send(200, "text/html", html);
}

void handlePortalSave() {
    s_portalLastActivityMs = millis();
    if (!s_cfg || !s_server) return;

    bool newKeyProvided = s_server->hasArg("api_key") && s_server->arg("api_key").length() > 0;

    // Validate endpoints before modifying config (C2 security hardening)
    if (s_server->hasArg("ws_ep") && s_server->arg("ws_ep").length() > 0) {
        String newWs = s_server->arg("ws_ep");
        if (!ConfigManager::isAllowedGoogleEndpoint(newWs.c_str(), true)) {
            s_server->send(400, "text/html",
                           "<!DOCTYPE html><html><body style=\"background:#111;color:#f66;font-family:sans-serif;padding:20px\">"
                           "<h3>Rejected</h3><p>WebSocket endpoint must be wss://*.googleapis.com.</p>"
                           "<p><a href=\"/\" style=\"color:#4df\">Back</a></p></body></html>");
            return;
        }
        if (strcmp(newWs.c_str(), s_cfg->wsEndpoint) != 0 && !newKeyProvided) {
            s_server->send(400, "text/html",
                           "<!DOCTYPE html><html><body style=\"background:#111;color:#fa6;font-family:sans-serif;padding:20px\">"
                           "<h3>API Key Required</h3><p>Re-enter your API key whenever changing the endpoint.</p>"
                           "<p><a href=\"/\" style=\"color:#4df\">Back</a></p></body></html>");
            return;
        }
        copyField(s_cfg->wsEndpoint, sizeof(s_cfg->wsEndpoint), newWs);
    }

    if (s_server->hasArg("rest_ep") && s_server->arg("rest_ep").length() > 0) {
        String newRest = s_server->arg("rest_ep");
        if (!ConfigManager::isAllowedGoogleEndpoint(newRest.c_str(), false)) {
            s_server->send(400, "text/html",
                           "<!DOCTYPE html><html><body style=\"background:#111;color:#f66;font-family:sans-serif;padding:20px\">"
                           "<h3>Rejected</h3><p>REST endpoint must be https://*.googleapis.com.</p>"
                           "<p><a href=\"/\" style=\"color:#4df\">Back</a></p></body></html>");
            return;
        }
        if (strcmp(newRest.c_str(), s_cfg->restEndpoint) != 0 && !newKeyProvided) {
            s_server->send(400, "text/html",
                           "<!DOCTYPE html><html><body style=\"background:#111;color:#fa6;font-family:sans-serif;padding:20px\">"
                           "<h3>API Key Required</h3><p>Re-enter your API key whenever changing the endpoint.</p>"
                           "<p><a href=\"/\" style=\"color:#4df\">Back</a></p></body></html>");
            return;
        }
        copyField(s_cfg->restEndpoint, sizeof(s_cfg->restEndpoint), newRest);
    }

    for (size_t i = 0; i < MAX_WIFI_SLOTS; ++i) {
        String ks = "s" + String(i);
        String kp = "p" + String(i);
        if (s_server->hasArg(ks)) {
            copyField(s_cfg->wifi[i].ssid, sizeof(s_cfg->wifi[i].ssid), s_server->arg(ks));
        }
        if (s_server->hasArg(kp) && s_server->arg(kp).length() > 0) {
            copyField(s_cfg->wifi[i].password, sizeof(s_cfg->wifi[i].password), s_server->arg(kp));
        }
    }

    if (newKeyProvided) {
        copyField(s_cfg->apiKey, sizeof(s_cfg->apiKey), s_server->arg("api_key"));
    }
    if (s_server->hasArg("auth_mode")) {
        s_cfg->authMode = static_cast<uint8_t>(constrain(s_server->arg("auth_mode").toInt(), 0, 3));
    }
    if (s_server->hasArg("tx_model") && s_server->arg("tx_model").length() > 0) {
        copyField(s_cfg->transcribeModel, sizeof(s_cfg->transcribeModel), s_server->arg("tx_model"));
    }
    if (s_server->hasArg("tr_model") && s_server->arg("tr_model").length() > 0) {
        copyField(s_cfg->translateModel, sizeof(s_cfg->translateModel), s_server->arg("tr_model"));
    }
    if (s_server->hasArg("vocab")) {
        copyField(s_cfg->customVocab, sizeof(s_cfg->customVocab), s_server->arg("vocab"));
    }
    if (s_server->hasArg("dict_mode")) {
        s_cfg->dictationMode = static_cast<uint8_t>(constrain(s_server->arg("dict_mode").toInt(), 0, 1));
    }
    if (s_server->hasArg("type_ms")) {
        s_cfg->typingDelayMs = static_cast<uint16_t>(constrain(s_server->arg("type_ms").toInt(), 4, 80));
    }
    if (s_server->hasArg("ptt_btn")) {
        s_cfg->pttButton = static_cast<uint8_t>(constrain(s_server->arg("ptt_btn").toInt(), 0, 1));
    }
    if (s_server->hasArg("nl_mode")) {
        s_cfg->newlineMode = static_cast<uint8_t>(constrain(s_server->arg("nl_mode").toInt(), 0, 2));
    }
    if (s_server->hasArg("disp_to")) {
        s_cfg->displayTimeoutSec = static_cast<uint16_t>(constrain(s_server->arg("disp_to").toInt(), 0, 3600));
    }
    if (s_server->hasArg("max_rec")) {
        s_cfg->maxRecordSec = static_cast<uint16_t>(constrain(s_server->arg("max_rec").toInt(), 10, 300));
    }
    if (s_server->hasArg("idle_to")) {
        s_cfg->idleSessionTimeoutSec = static_cast<uint16_t>(constrain(s_server->arg("idle_to").toInt(), 15, 540));
    }
    if (s_server->hasArg("log_tx")) {
        s_cfg->logTranscripts = static_cast<uint8_t>(s_server->arg("log_tx").toInt() ? 1 : 0);
    }

    ConfigManager::save(*s_cfg);
    s_configChanged = true;

    s_server->send(200, "text/html",
                   "<!DOCTYPE html><html><body style=\"background:#111;color:#4f8;font-family:sans-serif;padding:20px\">"
                   "<h3>Saved!</h3><p>Closing setup portal and connecting Wi-Fi...</p></body></html>");

    // Defer stopConfigPortal() until AFTER WebServer::handleClient() returns (fixes C1 use-after-free)
    s_stopRequested = true;
    s_stopRequestedMs = millis();
}

}  // namespace

void init(AppConfig& cfg) {
    s_cfg = &cfg;
    uint64_t mac = ESP.getEfuseMac();
    snprintf(s_apSsid, sizeof(s_apSsid), "CardputerSTT-%04X",
             static_cast<unsigned>((mac >> 32) & 0xFFFF));

    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(true);
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);

    s_backoffMs = 2000;
    s_nextRetryMs = millis();
    if (ConfigManager::hasAnyWifi(cfg)) {
        beginStaAttempt();
    } else {
        Serial.println("[WIFI] No Wi-Fi SSID configured yet (press Fn+S for setup portal).");
    }
}

void requestReconnect() {
    s_backoffMs = 2000;
    s_nextRetryMs = millis();
    s_connecting = false;
    if (!s_portalActive && s_cfg && ConfigManager::hasAnyWifi(*s_cfg)) {
        WiFi.disconnect(false);
        beginStaAttempt();
    }
}

void update(AppConfig& cfg) {
    s_cfg = &cfg;

    if (s_portalActive) {
        if (s_dns) s_dns->processNextRequest();
        if (s_server) s_server->handleClient();

        // Execute deferred shutdown safely outside handleClient()
        if (s_stopRequested && (millis() - s_stopRequestedMs >= 200UL)) {
            s_stopRequested = false;
            stopConfigPortal();
            requestReconnect();
            return;
        }
        if (millis() - s_portalLastActivityMs >= PORTAL_TIMEOUT_MS) {
            Serial.println("[WIFI] Config portal timed out; closing temporary AP.");
            stopConfigPortal();
            requestReconnect();
        }
        return;
    }

    wl_status_t st = WiFi.status();
    if (st == WL_CONNECTED) {
        if (s_connecting || s_staIp[0] == '\0') {
            s_connecting = false;
            s_hasLastGoodSlot = true;
            s_backoffMs = 2000;
            String ip = WiFi.localIP().toString();
            strncpy(s_staIp, ip.c_str(), sizeof(s_staIp) - 1);
            s_staIp[sizeof(s_staIp) - 1] = '\0';
            Serial.printf("[WIFI] Connected SSID='%s' IP=%s RSSI=%d\n",
                          s_staSsid, s_staIp, WiFi.RSSI());
        }
        return;
    }

    s_staIp[0] = '\0';
    if (!ConfigManager::hasAnyWifi(cfg)) return;

    uint32_t now = millis();
    if (s_connecting) {
        if (now - s_connectStartMs >= CONNECT_ATTEMPT_TIMEOUT_MS) {
            Serial.printf("[WIFI] Connect timeout on '%s'; backoff %ums\n",
                          s_staSsid, static_cast<unsigned>(s_backoffMs));
            WiFi.disconnect(false);
            s_connecting = false;
            s_nextRetryMs = now + s_backoffMs;
            s_backoffMs = (s_backoffMs < 30000UL) ? (s_backoffMs * 2UL) : 30000UL;
        }
    } else if (static_cast<int32_t>(now - s_nextRetryMs) >= 0) {
        beginStaAttempt();
    }
}

bool isConnected() {
    return !s_portalActive && (WiFi.status() == WL_CONNECTED);
}

const char* currentSsid() {
    return s_staSsid;
}

const char* localIp() {
    return s_staIp;
}

int rssi() {
    return isConnected() ? WiFi.RSSI() : 0;
}

bool startConfigPortal(AppConfig& cfg) {
    s_cfg = &cfg;
    if (s_portalActive) return true;

    WiFi.disconnect(true);
    s_connecting = false;
    s_stopRequested = false;
    generateRandomApPassword();

    WiFi.mode(WIFI_AP);
    bool ok = WiFi.softAP(s_apSsid, s_apPass);
    if (!ok) {
        Serial.println("[WIFI] ERROR: Failed to start WPA2 SoftAP");
        return false;
    }

    IPAddress ip = WiFi.softAPIP();
    strncpy(s_apIp, ip.toString().c_str(), sizeof(s_apIp) - 1);
    s_apIp[sizeof(s_apIp) - 1] = '\0';

    s_dns = new DNSServer();
    s_dns->start(53, "*", ip);

    s_server = new WebServer(80);
    s_server->on("/", HTTP_GET, handlePortalRoot);
    s_server->on("/save", HTTP_POST, handlePortalSave);
    s_server->onNotFound(handlePortalRoot);
    s_server->begin();

    s_portalActive = true;
    s_portalLastActivityMs = millis();
    Serial.printf("[WIFI] Temporary WPA2 setup portal active: SSID='%s' IP=%s (password shown on LCD)\n",
                  s_apSsid, s_apIp);
    return true;
}

void stopConfigPortal() {
    if (!s_portalActive) return;
    s_stopRequested = false;
    if (s_server) {
        s_server->stop();
        delete s_server;
        s_server = nullptr;
    }
    if (s_dns) {
        s_dns->stop();
        delete s_dns;
        s_dns = nullptr;
    }
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(true);
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    s_portalActive = false;
    s_apPass[0] = '\0';
    Serial.println("[WIFI] Temporary setup portal closed.");
}

bool isPortalActive() {
    return s_portalActive;
}

bool consumeConfigChangedFlag() {
    if (!s_configChanged) return false;
    s_configChanged = false;
    return true;
}

const char* portalSsid() {
    return s_apSsid;
}

const char* portalPassword() {
    return s_apPass;
}

const char* portalIp() {
    return s_apIp;
}

}  // namespace WifiManager

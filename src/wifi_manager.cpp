#include "wifi_manager.h"
#include "config_manager.h"

#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_wpa2.h>
#include <string.h>

namespace WifiManager {

namespace {

constexpr uint32_t CONNECT_TIMEOUT_PSK_MS = 12000UL;
constexpr uint32_t CONNECT_TIMEOUT_EAP_MS = 18000UL;
constexpr uint32_t SCAN_TIMEOUT_MS = 10000UL;

AppConfig* s_cfg = nullptr;

char s_staIp[20] = "";
char s_staSsid[33] = "";

bool s_eapEnabled = false;
bool s_wasConnected = false;
volatile bool s_disconnectedForApp = false;

// Event-driven Wi-Fi state (avoids stale WL_CONNECTED races during reconnect)
volatile uint32_t s_gotIpGen = 0;
uint32_t s_attemptGotIpGen = 0;
volatile bool s_scanDoneEvent = false;
bool s_eventsRegistered = false;

size_t s_slotIndex = 0;
size_t s_lastGoodSlot = 0;
bool s_hasLastGoodSlot = false;
bool s_connecting = false;
bool s_currentIsEnterprise = false;
uint32_t s_connectStartMs = 0;
uint32_t s_nextRetryMs = 0;
uint32_t s_backoffMs = 2000;

// Async scan state
bool s_scanning = false;
bool s_scanFailed = false;
bool s_scanCompleteFlag = false;
uint32_t s_scanStartMs = 0;
WifiScanEntry s_scanResults[MAX_SCAN_RESULTS];
size_t s_scanCount = 0;

void onWifiEvent(arduino_event_id_t event, arduino_event_info_t info) {
    (void)info;
    switch (event) {
        case ARDUINO_EVENT_WIFI_STA_GOT_IP:
            s_gotIpGen = s_gotIpGen + 1;
            break;
        case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
            if (s_wasConnected) {
                s_disconnectedForApp = true;
            }
            break;
        case ARDUINO_EVENT_WIFI_SCAN_DONE:
            s_scanDoneEvent = true;
            break;
        default:
            break;
    }
}

void clearEnterpriseState() {
    if (s_eapEnabled) {
        esp_wifi_sta_wpa2_ent_disable();
        s_eapEnabled = false;
    }
    esp_wifi_sta_wpa2_ent_clear_identity();
    esp_wifi_sta_wpa2_ent_clear_username();
    esp_wifi_sta_wpa2_ent_clear_password();
}

bool pickNextConfiguredSlot(size_t& outIdx) {
    if (!s_cfg) return false;
    if (s_hasLastGoodSlot && ConfigManager::hasUsableWifiSlot(s_cfg->wifi[s_lastGoodSlot])) {
        outIdx = s_lastGoodSlot;
        s_hasLastGoodSlot = false;  // Prioritize once per drop; rotate if it fails
        s_slotIndex = (outIdx + 1) % MAX_WIFI_SLOTS;
        return true;
    }
    for (size_t offset = 0; offset < MAX_WIFI_SLOTS; ++offset) {
        size_t idx = (s_slotIndex + offset) % MAX_WIFI_SLOTS;
        if (ConfigManager::hasUsableWifiSlot(s_cfg->wifi[idx])) {
            outIdx = idx;
            s_slotIndex = (idx + 1) % MAX_WIFI_SLOTS;
            return true;
        }
    }
    return false;
}

bool beginStaAttemptSlot(size_t idx) {
    if (!s_cfg || s_scanning || idx >= MAX_WIFI_SLOTS) return false;
    const WifiCredSlot& slot = s_cfg->wifi[idx];
    if (!ConfigManager::hasUsableWifiSlot(slot)) {
        Serial.printf("[WIFI] Skipping unusable slot %u (ssid='%s', auth=%u)\n",
                      static_cast<unsigned>(idx), slot.ssid, static_cast<unsigned>(slot.authType));
        return false;
    }

    WiFi.mode(WIFI_STA);
    // Modem sleep is required for reliable BLE + Wi-Fi coexistence on ESP32-S3
    WiFi.setSleep(true);
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    WiFi.setAutoReconnect(false);

    clearEnterpriseState();
    s_staIp[0] = '\0';
    s_wasConnected = false;
    s_attemptGotIpGen = s_gotIpGen;

    WifiAuthType auth = static_cast<WifiAuthType>(slot.authType);
    if (auth == WifiAuthType::EAP_PEAP || auth == WifiAuthType::EAP_TTLS) {
        // Never fall back to PSK/Open for Enterprise slots
        if (slot.username[0] == '\0') {
            Serial.printf("[WIFI] Enterprise slot %u missing username; aborting.\n",
                          static_cast<unsigned>(idx));
            return false;
        }

        // Enterprise without a pinned CA cert (explicitly permitted for standalone on-device setup;
        // server certificate is not verified). Use "anonymous" outer identity so the real username
        // is not sent in cleartext before the inner TLS tunnel is established.
        static constexpr const char OUTER_ANON[] = "anonymous";
        esp_err_t err = ESP_OK;
        err = esp_wifi_sta_wpa2_ent_set_disable_time_check(true);
        if (err == ESP_OK) {
            err = esp_wifi_sta_wpa2_ent_set_identity(
                reinterpret_cast<const unsigned char*>(OUTER_ANON), sizeof(OUTER_ANON) - 1);
        }
        if (err == ESP_OK) {
            err = esp_wifi_sta_wpa2_ent_set_username(
                reinterpret_cast<const unsigned char*>(slot.username),
                static_cast<int>(strlen(slot.username)));
        }
        if (err == ESP_OK && slot.password[0] != '\0') {
            err = esp_wifi_sta_wpa2_ent_set_password(
                reinterpret_cast<const unsigned char*>(slot.password),
                static_cast<int>(strlen(slot.password)));
        }
        if (err == ESP_OK && auth == WifiAuthType::EAP_TTLS) {
            err = esp_wifi_sta_wpa2_ent_set_ttls_phase2_method(ESP_EAP_TTLS_PHASE2_MSCHAPV2);
        }
        if (err == ESP_OK) {
            err = esp_wifi_sta_wpa2_ent_enable();
        }
        if (err != ESP_OK) {
            Serial.printf("[WIFI] ERROR: Enterprise setup failed (err=0x%x)\n", static_cast<unsigned>(err));
            clearEnterpriseState();
            return false;
        }
        s_eapEnabled = true;

        WiFi.setMinSecurity(WIFI_AUTH_WPA2_ENTERPRISE);
        Serial.printf("[WIFI] Connecting Enterprise (%s) slot %u SSID='%s' (no CA verification)...\n",
                      (auth == WifiAuthType::EAP_TTLS) ? "EAP/TTLS-MSv2" : "EAP",
                      static_cast<unsigned>(idx), slot.ssid);
        WiFi.begin(slot.ssid);
        s_currentIsEnterprise = true;
    } else {
        if (!ConfigManager::isValidWifiPsk(slot.password)) {
            Serial.printf("[WIFI] Personal slot %u has invalid PSK length; skipping.\n",
                          static_cast<unsigned>(idx));
            return false;
        }
        if (slot.password[0] != '\0') {
            WiFi.setMinSecurity(WIFI_AUTH_WPA_PSK);
            Serial.printf("[WIFI] Connecting WPA/WPA2-PSK slot %u SSID='%s'...\n",
                          static_cast<unsigned>(idx), slot.ssid);
            WiFi.begin(slot.ssid, slot.password);
        } else {
            WiFi.setMinSecurity(WIFI_AUTH_OPEN);
            Serial.printf("[WIFI] Connecting OPEN slot %u SSID='%s'...\n",
                          static_cast<unsigned>(idx), slot.ssid);
            WiFi.begin(slot.ssid);
        }
        s_currentIsEnterprise = false;
    }

    strncpy(s_staSsid, slot.ssid, sizeof(s_staSsid) - 1);
    s_staSsid[sizeof(s_staSsid) - 1] = '\0';
    s_lastGoodSlot = idx;
    s_connecting = true;
    s_connectStartMs = millis();
    return true;
}

void beginStaAttempt() {
    if (!s_cfg || s_scanning) return;
    size_t idx = 0;
    if (!pickNextConfiguredSlot(idx)) {
        return;
    }
    if (!beginStaAttemptSlot(idx)) {
        s_nextRetryMs = millis() + s_backoffMs;
        s_backoffMs = (s_backoffMs < 30000UL) ? (s_backoffMs * 2UL) : 30000UL;
    }
}

void collectScanResultsFromArduino() {
    s_scanCount = 0;
    // Arduino's WiFiGenericClass::_eventCallback already ran WiFiScanClass::_scanDone()
    // before invoking our onWifiEvent, moving the ESP-IDF AP records into WiFiScanClass.
    int16_t found = WiFi.scanComplete();
    if (found < 0) {
        Serial.printf("[WIFI] Scan completed with error code %d\n", static_cast<int>(found));
        s_scanFailed = true;
        WiFi.scanDelete();
        return;
    }

    for (int16_t i = 0; i < found; ++i) {
        String ssidStr = WiFi.SSID(static_cast<uint8_t>(i));
        if (ssidStr.length() == 0) continue;

        int32_t rssiVal = WiFi.RSSI(static_cast<uint8_t>(i));
        if (rssiVal < -127) rssiVal = -127;
        if (rssiVal > 0) rssiVal = 0;
        int8_t rssi8 = static_cast<int8_t>(rssiVal);

        wifi_auth_mode_t enc = WiFi.encryptionType(static_cast<uint8_t>(i));
        bool isOpen = (enc == WIFI_AUTH_OPEN);
        bool isEnt = (enc == WIFI_AUTH_WPA2_ENTERPRISE || enc == WIFI_AUTH_WPA3_ENT_192);

        bool merged = false;
        for (size_t j = 0; j < s_scanCount; ++j) {
            if (strcmp(s_scanResults[j].ssid, ssidStr.c_str()) == 0) {
                if (rssi8 > s_scanResults[j].rssi) {
                    s_scanResults[j].rssi = rssi8;
                }
                if (isEnt) s_scanResults[j].isEnterprise = true;
                if (!isOpen) s_scanResults[j].isOpen = false;
                merged = true;
                break;
            }
        }
        if (merged) continue;

        if (s_scanCount < MAX_SCAN_RESULTS) {
            WifiScanEntry& e = s_scanResults[s_scanCount++];
            strncpy(e.ssid, ssidStr.c_str(), sizeof(e.ssid) - 1);
            e.ssid[sizeof(e.ssid) - 1] = '\0';
            e.rssi = rssi8;
            e.isOpen = isOpen;
            e.isEnterprise = isEnt;
        } else {
            size_t weakest = 0;
            for (size_t j = 1; j < MAX_SCAN_RESULTS; ++j) {
                if (s_scanResults[j].rssi < s_scanResults[weakest].rssi) {
                    weakest = j;
                }
            }
            if (rssi8 > s_scanResults[weakest].rssi) {
                WifiScanEntry& e = s_scanResults[weakest];
                strncpy(e.ssid, ssidStr.c_str(), sizeof(e.ssid) - 1);
                e.ssid[sizeof(e.ssid) - 1] = '\0';
                e.rssi = rssi8;
                e.isOpen = isOpen;
                e.isEnterprise = isEnt;
            }
        }
    }

    WiFi.scanDelete();

    // Insertion sort descending by RSSI
    for (size_t i = 1; i < s_scanCount; ++i) {
        WifiScanEntry key = s_scanResults[i];
        size_t j = i;
        while (j > 0 && s_scanResults[j - 1].rssi < key.rssi) {
            s_scanResults[j] = s_scanResults[j - 1];
            --j;
        }
        s_scanResults[j] = key;
    }

    Serial.printf("[WIFI] Scan finished: %d raw, %u unique networks\n",
                  static_cast<int>(found), static_cast<unsigned>(s_scanCount));
}

}  // namespace

void init(AppConfig& cfg) {
    s_cfg = &cfg;

    if (!s_eventsRegistered) {
        WiFi.onEvent(onWifiEvent);
        s_eventsRegistered = true;
    }

    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(true);
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    WiFi.setMinSecurity(WIFI_AUTH_WPA_PSK);

    s_backoffMs = 2000;
    s_nextRetryMs = millis();
    if (ConfigManager::hasAnyWifi(cfg)) {
        beginStaAttempt();
    } else {
        Serial.println("[WIFI] No Wi-Fi SSID configured yet (press Fn+S for on-device Settings).");
    }
}

void disconnect() {
    cancelScan();
    s_connecting = false;
    s_wasConnected = false;
    s_staIp[0] = '\0';
    s_staSsid[0] = '\0';
    WiFi.disconnect(false, true);  // Erase cached AP config so next begin() always re-associates
    clearEnterpriseState();
}

void requestReconnect() {
    disconnect();
    s_backoffMs = 2000;
    s_nextRetryMs = millis();
    if (s_cfg && ConfigManager::hasAnyWifi(*s_cfg)) {
        beginStaAttempt();
    }
}

bool connectSlot(size_t slotIndex) {
    if (!s_cfg || slotIndex >= MAX_WIFI_SLOTS) return false;
    if (!ConfigManager::hasUsableWifiSlot(s_cfg->wifi[slotIndex])) return false;

    disconnect();
    s_backoffMs = 2000;
    s_nextRetryMs = millis();
    s_lastGoodSlot = slotIndex;
    s_hasLastGoodSlot = true;
    s_slotIndex = (slotIndex + 1) % MAX_WIFI_SLOTS;

    return beginStaAttemptSlot(slotIndex);
}

bool startScan() {
    if (s_scanning) return true;

    WiFi.mode(WIFI_STA);
    // Stop any previous driver scan cleanly and clear cached Arduino results
    esp_wifi_scan_stop();
    WiFi.scanDelete();

    // Abort any in-progress STA association so scan doesn't return ESP_ERR_WIFI_STATE
    if (s_connecting && WiFi.status() != WL_CONNECTED) {
        WiFi.disconnect(false, true);
        clearEnterpriseState();
        s_connecting = false;
    }

    s_scanCount = 0;
    s_scanFailed = false;
    s_scanCompleteFlag = false;
    s_scanDoneEvent = false;

    wifi_scan_config_t scanCfg;
    memset(&scanCfg, 0, sizeof(scanCfg));
    scanCfg.show_hidden = false;
    scanCfg.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    scanCfg.scan_time.active.min = 100;
    scanCfg.scan_time.active.max = 300;

    esp_err_t rc = esp_wifi_scan_start(&scanCfg, false);
    if (rc != ESP_OK) {
        // Retry once after clean disconnect if STA state blocked scan
        WiFi.disconnect(false, true);
        clearEnterpriseState();
        s_connecting = false;
        s_wasConnected = false;
        s_staIp[0] = '\0';
        delay(20);
        rc = esp_wifi_scan_start(&scanCfg, false);
    }
    if (rc != ESP_OK) {
        Serial.printf("[WIFI] Async scan failed to start (err=0x%x)\n", static_cast<unsigned>(rc));
        s_scanFailed = true;
        s_scanCompleteFlag = true;
        return false;
    }

    s_scanning = true;
    s_scanStartMs = millis();
    Serial.println("[WIFI] Started async Wi-Fi scan...");
    return true;
}

void cancelScan() {
    if (s_scanning) {
        esp_wifi_scan_stop();
    }
    WiFi.scanDelete();
    s_scanning = false;
    s_scanDoneEvent = false;
    s_scanCompleteFlag = false;
}

bool isScanning() {
    return s_scanning;
}

bool scanFailed() {
    return s_scanFailed;
}

bool consumeScanCompleteFlag() {
    if (!s_scanCompleteFlag) return false;
    s_scanCompleteFlag = false;
    return true;
}

size_t scanResultCount() {
    return s_scanCount;
}

const WifiScanEntry* scanResults() {
    return s_scanResults;
}

bool consumeDisconnectedEvent() {
    if (!s_disconnectedForApp) return false;
    s_disconnectedForApp = false;
    return true;
}

void update(AppConfig& cfg) {
    s_cfg = &cfg;

    if (s_scanning) {
        if (s_scanDoneEvent) {
            s_scanDoneEvent = false;
            collectScanResultsFromArduino();
            s_scanning = false;
            s_scanCompleteFlag = true;
        } else if (millis() - s_scanStartMs >= SCAN_TIMEOUT_MS) {
            Serial.println("[WIFI] Scan timed out");
            esp_wifi_scan_stop();
            WiFi.scanDelete();
            s_scanning = false;
            s_scanFailed = true;
            s_scanCompleteFlag = true;
        }
        return;
    }

    wl_status_t st = WiFi.status();
    if (st == WL_CONNECTED) {
        // Ignore stale WL_CONNECTED from a previous AP until a fresh GOT_IP event arrives
        if (s_connecting && s_gotIpGen == s_attemptGotIpGen) {
            uint32_t timeoutMs = s_currentIsEnterprise ? CONNECT_TIMEOUT_EAP_MS : CONNECT_TIMEOUT_PSK_MS;
            if (millis() - s_connectStartMs >= timeoutMs) {
                Serial.printf("[WIFI] Connect timeout waiting for fresh IP on '%s'\n", s_staSsid);
                WiFi.disconnect(false, true);
                clearEnterpriseState();
                s_connecting = false;
                s_nextRetryMs = millis() + s_backoffMs;
                s_backoffMs = (s_backoffMs < 30000UL) ? (s_backoffMs * 2UL) : 30000UL;
            }
            return;
        }

        if (s_connecting || !s_wasConnected || s_staIp[0] == '\0') {
            s_connecting = false;
            s_wasConnected = true;
            s_hasLastGoodSlot = true;
            s_backoffMs = 2000;
            String ip = WiFi.localIP().toString();
            strncpy(s_staIp, ip.c_str(), sizeof(s_staIp) - 1);
            s_staIp[sizeof(s_staIp) - 1] = '\0';
            String curSsid = WiFi.SSID();
            if (curSsid.length() > 0) {
                strncpy(s_staSsid, curSsid.c_str(), sizeof(s_staSsid) - 1);
                s_staSsid[sizeof(s_staSsid) - 1] = '\0';
            }
            Serial.printf("[WIFI] Connected SSID='%s' IP=%s RSSI=%d\n",
                          s_staSsid, s_staIp, WiFi.RSSI());
        }
        return;
    }

    if (s_wasConnected) {
        s_wasConnected = false;
        s_disconnectedForApp = true;
    }
    s_staIp[0] = '\0';
    if (!ConfigManager::hasAnyWifi(cfg)) return;

    uint32_t now = millis();
    if (s_connecting) {
        uint32_t elapsed = now - s_connectStartMs;
        uint32_t timeoutMs = s_currentIsEnterprise ? CONNECT_TIMEOUT_EAP_MS : CONNECT_TIMEOUT_PSK_MS;
        bool hardFail = (elapsed >= 800UL) &&
                        (st == WL_CONNECT_FAILED || st == WL_NO_SSID_AVAIL);
        if (hardFail || elapsed >= timeoutMs) {
            Serial.printf("[WIFI] %s on '%s' (status=%d); backoff %ums\n",
                          hardFail ? "Connect failed" : "Connect timeout",
                          s_staSsid, static_cast<int>(st), static_cast<unsigned>(s_backoffMs));
            WiFi.disconnect(false, true);
            clearEnterpriseState();
            s_connecting = false;
            s_nextRetryMs = now + s_backoffMs;
            s_backoffMs = (s_backoffMs < 30000UL) ? (s_backoffMs * 2UL) : 30000UL;
        }
    } else if (static_cast<int32_t>(now - s_nextRetryMs) >= 0) {
        beginStaAttempt();
    }
}

bool isConnected() {
    return s_wasConnected && !s_connecting && (WiFi.status() == WL_CONNECTED);
}

bool isConnecting() {
    return s_connecting;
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

}  // namespace WifiManager

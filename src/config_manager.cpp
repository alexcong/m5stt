#include "config_manager.h"

#include <Arduino.h>
#include <Preferences.h>
#include <ctype.h>
#include <string.h>

namespace ConfigManager {

namespace {

constexpr const char* NVS_NS = "m5stt";

void copyStr(char* dst, size_t dstSize, const char* src) {
    if (!dst || dstSize == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    strncpy(dst, src, dstSize - 1);
    dst[dstSize - 1] = '\0';
}

void readString(Preferences& prefs, const char* key, char* dst, size_t dstSize, const char* defVal) {
    String v = prefs.getString(key, defVal ? defVal : "");
    copyStr(dst, dstSize, v.c_str());
}

void sanitizeConfig(AppConfig& cfg) {
    if (cfg.authMode > static_cast<uint8_t>(AuthMode::EPHEMERAL_TOKEN)) {
        cfg.authMode = static_cast<uint8_t>(AuthMode::API_KEY_QUERY);
    }
    if (cfg.dictationMode > static_cast<uint8_t>(DictationMode::MANDARIN_TO_ENGLISH)) {
        cfg.dictationMode = static_cast<uint8_t>(DictationMode::ENGLISH_SMART);
    }
    if (cfg.pttButton > static_cast<uint8_t>(PttButtonMode::KEY_FN_SPACE_ONLY)) {
        cfg.pttButton = static_cast<uint8_t>(PttButtonMode::BTN_G0_AND_KB);
    }
    if (cfg.newlineMode > static_cast<uint8_t>(NewlineMode::ENTER)) {
        cfg.newlineMode = static_cast<uint8_t>(NewlineMode::SPACE);
    }
    if (cfg.typingDelayMs < 4) cfg.typingDelayMs = 4;
    if (cfg.typingDelayMs > 80) cfg.typingDelayMs = 80;
    if (cfg.maxRecordSec < 10) cfg.maxRecordSec = 10;
    if (cfg.maxRecordSec > 300) cfg.maxRecordSec = 300;
    if (cfg.idleSessionTimeoutSec < 15) cfg.idleSessionTimeoutSec = 15;
    if (cfg.idleSessionTimeoutSec > 540) cfg.idleSessionTimeoutSec = 540;
    if (cfg.displayBrightness < 20) cfg.displayBrightness = 20;
    cfg.logTranscripts = cfg.logTranscripts ? 1 : 0;

    if (!isAllowedGoogleEndpoint(cfg.wsEndpoint, true)) {
        copyStr(cfg.wsEndpoint, sizeof(cfg.wsEndpoint),
                "wss://generativelanguage.googleapis.com/ws/"
                "google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent");
    }
    if (!isAllowedGoogleEndpoint(cfg.restEndpoint, false)) {
        copyStr(cfg.restEndpoint, sizeof(cfg.restEndpoint),
                "https://generativelanguage.googleapis.com/v1beta/models");
    }
}

}  // namespace

bool isAllowedGoogleEndpoint(const char* url, bool requireWss) {
    if (!url) return false;
    const char* p = nullptr;
    if (requireWss) {
        if (strncmp(url, "wss://", 6) != 0) return false;
        p = url + 6;
    } else {
        if (strncmp(url, "https://", 8) != 0) return false;
        p = url + 8;
    }

    // Reject credentials / userinfo in authority (user@host)
    const char* slash = strchr(p, '/');
    const char* authEnd = slash ? slash : (p + strlen(p));
    for (const char* q = p; q < authEnd; ++q) {
        if (*q == '@' || *q == '?' || *q == '#') return false;
    }

    const char* colon = nullptr;
    for (const char* q = p; q < authEnd; ++q) {
        if (*q == ':') {
            colon = q;
            break;
        }
    }
    size_t hostLen = static_cast<size_t>((colon ? colon : authEnd) - p);
    if (hostLen == 0 || hostLen >= 128) return false;

    char host[128];
    for (size_t i = 0; i < hostLen; ++i) {
        char c = static_cast<char>(tolower(static_cast<unsigned char>(p[i])));
        if (!(isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-')) {
            return false;
        }
        host[i] = c;
    }
    host[hostLen] = '\0';

    // Exact match or subdomain of googleapis.com (excludes Cloud Run *.run.app / *.web.app)
    if (strcmp(host, "generativelanguage.googleapis.com") == 0) return true;
    static constexpr const char SUFFIX[] = ".googleapis.com";
    constexpr size_t suffixLen = sizeof(SUFFIX) - 1;
    if (hostLen > suffixLen && strcmp(host + hostLen - suffixLen, SUFFIX) == 0) {
        return true;
    }
    return false;
}

void loadDefaults(AppConfig& cfg) {
    memset(&cfg, 0, sizeof(cfg));
    copyStr(cfg.wsEndpoint, sizeof(cfg.wsEndpoint),
            "wss://generativelanguage.googleapis.com/ws/"
            "google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent");
    copyStr(cfg.restEndpoint, sizeof(cfg.restEndpoint),
            "https://generativelanguage.googleapis.com/v1beta/models");
    copyStr(cfg.transcribeModel, sizeof(cfg.transcribeModel), "gemini-3.5-transcribe-live");
    copyStr(cfg.translateModel, sizeof(cfg.translateModel), "gemini-3.5-flash-lite");
    copyStr(cfg.customVocab, sizeof(cfg.customVocab),
            "CUDA,Python,MATLAB,ESP32-S3,Cardputer,PlatformIO,NimBLE,Gemini");
    cfg.authMode = static_cast<uint8_t>(AuthMode::API_KEY_QUERY);
    cfg.dictationMode = static_cast<uint8_t>(DictationMode::ENGLISH_SMART);
    cfg.typingDelayMs = 12;
    cfg.pttButton = static_cast<uint8_t>(PttButtonMode::BTN_G0_AND_KB);
    cfg.newlineMode = static_cast<uint8_t>(NewlineMode::SPACE);
    cfg.displayTimeoutSec = 60;
    cfg.maxRecordSec = 90;
    cfg.idleSessionTimeoutSec = 60;
    cfg.logTranscripts = 0;
    cfg.displayBrightness = 160;
}

bool load(AppConfig& cfg) {
    loadDefaults(cfg);

    Preferences prefs;
    if (!prefs.begin(NVS_NS, true)) {
        Serial.println("[CFG] NVS namespace not initialized yet; using defaults.");
        return false;
    }

    for (size_t i = 0; i < MAX_WIFI_SLOTS; ++i) {
        char kSsid[16], kPass[16];
        snprintf(kSsid, sizeof(kSsid), "wifi_s%u", static_cast<unsigned>(i));
        snprintf(kPass, sizeof(kPass), "wifi_p%u", static_cast<unsigned>(i));
        readString(prefs, kSsid, cfg.wifi[i].ssid, sizeof(cfg.wifi[i].ssid), "");
        readString(prefs, kPass, cfg.wifi[i].password, sizeof(cfg.wifi[i].password), "");
    }

    readString(prefs, "api_key", cfg.apiKey, sizeof(cfg.apiKey), "");
    cfg.authMode = prefs.getUChar("auth_mode", cfg.authMode);
    readString(prefs, "ws_ep", cfg.wsEndpoint, sizeof(cfg.wsEndpoint), cfg.wsEndpoint);
    readString(prefs, "rest_ep", cfg.restEndpoint, sizeof(cfg.restEndpoint), cfg.restEndpoint);
    readString(prefs, "tx_model", cfg.transcribeModel, sizeof(cfg.transcribeModel), cfg.transcribeModel);
    readString(prefs, "tr_model", cfg.translateModel, sizeof(cfg.translateModel), cfg.translateModel);
    readString(prefs, "vocab", cfg.customVocab, sizeof(cfg.customVocab), cfg.customVocab);

    cfg.dictationMode = prefs.getUChar("dict_mode", cfg.dictationMode);
    cfg.typingDelayMs = prefs.getUShort("type_ms", cfg.typingDelayMs);
    cfg.pttButton = prefs.getUChar("ptt_btn", cfg.pttButton);
    cfg.newlineMode = prefs.getUChar("nl_mode", cfg.newlineMode);
    cfg.displayTimeoutSec = prefs.getUShort("disp_to", cfg.displayTimeoutSec);
    cfg.maxRecordSec = prefs.getUShort("max_rec", cfg.maxRecordSec);
    cfg.idleSessionTimeoutSec = prefs.getUShort("idle_to", cfg.idleSessionTimeoutSec);
    cfg.logTranscripts = prefs.getUChar("log_tx", cfg.logTranscripts);
    cfg.displayBrightness = prefs.getUChar("bright", cfg.displayBrightness);

    sanitizeConfig(cfg);
    prefs.end();
    return true;
}

bool save(const AppConfig& cfgIn) {
    AppConfig cfg = cfgIn;
    sanitizeConfig(cfg);

    Preferences prefs;
    if (!prefs.begin(NVS_NS, false)) {
        Serial.println("[CFG] ERROR: Failed to open NVS for write");
        return false;
    }

    for (size_t i = 0; i < MAX_WIFI_SLOTS; ++i) {
        char kSsid[16], kPass[16];
        snprintf(kSsid, sizeof(kSsid), "wifi_s%u", static_cast<unsigned>(i));
        snprintf(kPass, sizeof(kPass), "wifi_p%u", static_cast<unsigned>(i));
        prefs.putString(kSsid, cfg.wifi[i].ssid);
        prefs.putString(kPass, cfg.wifi[i].password);
    }

    prefs.putString("api_key", cfg.apiKey);
    prefs.putUChar("auth_mode", cfg.authMode);
    prefs.putString("ws_ep", cfg.wsEndpoint);
    prefs.putString("rest_ep", cfg.restEndpoint);
    prefs.putString("tx_model", cfg.transcribeModel);
    prefs.putString("tr_model", cfg.translateModel);
    prefs.putString("vocab", cfg.customVocab);

    prefs.putUChar("dict_mode", cfg.dictationMode);
    prefs.putUShort("type_ms", cfg.typingDelayMs);
    prefs.putUChar("ptt_btn", cfg.pttButton);
    prefs.putUChar("nl_mode", cfg.newlineMode);
    prefs.putUShort("disp_to", cfg.displayTimeoutSec);
    prefs.putUShort("max_rec", cfg.maxRecordSec);
    prefs.putUShort("idle_to", cfg.idleSessionTimeoutSec);
    prefs.putUChar("log_tx", cfg.logTranscripts);
    prefs.putUChar("bright", cfg.displayBrightness);

    prefs.end();
    Serial.println("[CFG] Saved configuration to NVS.");
    return true;
}

bool resetDefaults(AppConfig& cfg) {
    Preferences prefs;
    if (prefs.begin(NVS_NS, false)) {
        prefs.clear();
        prefs.end();
    }
    loadDefaults(cfg);
    return save(cfg);
}

bool hasAnyWifi(const AppConfig& cfg) {
    for (size_t i = 0; i < MAX_WIFI_SLOTS; ++i) {
        if (cfg.wifi[i].ssid[0] != '\0') return true;
    }
    return false;
}

bool hasApiKey(const AppConfig& cfg) {
    return cfg.apiKey[0] != '\0';
}

void printSanitized(const AppConfig& cfg) {
    Serial.println("[CFG] --- Configuration (credentials redacted) ---");
    for (size_t i = 0; i < MAX_WIFI_SLOTS; ++i) {
        if (cfg.wifi[i].ssid[0] != '\0') {
            Serial.printf("[CFG] WiFi[%u]: ssid='%s' pass=%s\n",
                          static_cast<unsigned>(i),
                          cfg.wifi[i].ssid,
                          cfg.wifi[i].password[0] ? "<set>" : "<open>");
        }
    }
    Serial.printf("[CFG] apiKey: %s (len=%u) authMode=%u\n",
                  cfg.apiKey[0] ? "<configured>" : "<empty>",
                  static_cast<unsigned>(strlen(cfg.apiKey)),
                  static_cast<unsigned>(cfg.authMode));
    Serial.printf("[CFG] wsEndpoint: %s\n", cfg.wsEndpoint);
    Serial.printf("[CFG] transcribeModel: %s\n", cfg.transcribeModel);
    Serial.printf("[CFG] translateModel: %s\n", cfg.translateModel);
    Serial.printf("[CFG] mode=%s typeDelay=%ums ptt=%u nl=%u dispTimeout=%us maxRec=%us idleSess=%us logTx=%u\n",
                  dictationModeShort(static_cast<DictationMode>(cfg.dictationMode)),
                  static_cast<unsigned>(cfg.typingDelayMs),
                  static_cast<unsigned>(cfg.pttButton),
                  static_cast<unsigned>(cfg.newlineMode),
                  static_cast<unsigned>(cfg.displayTimeoutSec),
                  static_cast<unsigned>(cfg.maxRecordSec),
                  static_cast<unsigned>(cfg.idleSessionTimeoutSec),
                  static_cast<unsigned>(cfg.logTranscripts));
}

}  // namespace ConfigManager

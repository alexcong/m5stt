#include "config_manager.h"

#include <Arduino.h>
#include <Preferences.h>
#include <ctype.h>
#include <string.h>

namespace ConfigManager {

namespace {

constexpr const char* NVS_NS = "m5stt";
constexpr uint32_t WIFI_REC_MAGIC = 0x57463031UL;  // "WF01"
constexpr uint8_t WIFI_REC_VERSION = 1;

struct __attribute__((packed)) WifiSlotRecord {
    uint32_t magic;
    uint8_t version;
    uint8_t authType;
    char ssid[33];
    char username[65];
    char password[65];
};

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

bool writeStringChecked(Preferences& prefs, const char* key, const char* value) {
    const char* s = value ? value : "";
    size_t len = strlen(s);
    size_t written = prefs.putString(key, s);
    if (len == 0) {
        return prefs.isKey(key);
    }
    return written == len;
}

bool writeUCharChecked(Preferences& prefs, const char* key, uint8_t value) {
    return prefs.putUChar(key, value) == sizeof(uint8_t);
}

bool writeUShortChecked(Preferences& prefs, const char* key, uint16_t value) {
    return prefs.putUShort(key, value) == sizeof(uint16_t);
}

bool writeWifiSlotAtomic(Preferences& prefs, size_t idx, const WifiCredSlot& slot) {
    char key[16];
    snprintf(key, sizeof(key), "wifi_r%u", static_cast<unsigned>(idx));
    WifiSlotRecord rec;
    memset(&rec, 0, sizeof(rec));
    rec.magic = WIFI_REC_MAGIC;
    rec.version = WIFI_REC_VERSION;
    rec.authType = slot.authType;
    copyStr(rec.ssid, sizeof(rec.ssid), slot.ssid);
    copyStr(rec.username, sizeof(rec.username), slot.username);
    copyStr(rec.password, sizeof(rec.password), slot.password);
    return prefs.putBytes(key, &rec, sizeof(rec)) == sizeof(rec);
}

bool readWifiSlotAtomic(Preferences& prefs, size_t idx, WifiCredSlot& slot) {
    char key[16];
    snprintf(key, sizeof(key), "wifi_r%u", static_cast<unsigned>(idx));
    if (prefs.getBytesLength(key) != sizeof(WifiSlotRecord)) {
        return false;
    }
    WifiSlotRecord rec;
    memset(&rec, 0, sizeof(rec));
    if (prefs.getBytes(key, &rec, sizeof(rec)) != sizeof(rec)) {
        return false;
    }
    if (rec.magic != WIFI_REC_MAGIC || rec.version != WIFI_REC_VERSION) {
        return false;
    }
    rec.ssid[sizeof(rec.ssid) - 1] = '\0';
    rec.username[sizeof(rec.username) - 1] = '\0';
    rec.password[sizeof(rec.password) - 1] = '\0';
    copyStr(slot.ssid, sizeof(slot.ssid), rec.ssid);
    copyStr(slot.username, sizeof(slot.username), rec.username);
    copyStr(slot.password, sizeof(slot.password), rec.password);
    slot.authType = rec.authType;
    return true;
}

}  // namespace

bool isValidModelName(const char* model) {
    if (!model || model[0] == '\0') return false;
    size_t len = strlen(model);
    if (len >= 64) return false;
    if (model[0] == '/' || model[len - 1] == '/') return false;
    if (strstr(model, "..") != nullptr) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(model[i]);
        if (!(isalnum(c) || c == '-' || c == '_' || c == '.' || c == '/')) {
            return false;
        }
    }
    return true;
}

bool isValidWifiPsk(const char* passphrase) {
    if (!passphrase || passphrase[0] == '\0') return true;  // Open network
    size_t len = strlen(passphrase);
    if (len >= 8 && len <= 63) {
        for (size_t i = 0; i < len; ++i) {
            unsigned char c = static_cast<unsigned char>(passphrase[i]);
            if (c < 0x20 || c > 0x7E) return false;
        }
        return true;
    }
    if (len == 64) {
        for (size_t i = 0; i < len; ++i) {
            if (!isxdigit(static_cast<unsigned char>(passphrase[i]))) return false;
        }
        return true;
    }
    return false;
}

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

void sanitize(AppConfig& cfg) {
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

    for (size_t i = 0; i < MAX_WIFI_SLOTS; ++i) {
        cfg.wifi[i].ssid[sizeof(cfg.wifi[i].ssid) - 1] = '\0';
        cfg.wifi[i].username[sizeof(cfg.wifi[i].username) - 1] = '\0';
        cfg.wifi[i].password[sizeof(cfg.wifi[i].password) - 1] = '\0';
        if (cfg.wifi[i].authType > static_cast<uint8_t>(WifiAuthType::EAP_TTLS)) {
            cfg.wifi[i].authType = static_cast<uint8_t>(WifiAuthType::PSK);
        }
    }

    if (!isValidModelName(cfg.transcribeModel) ||
        strcmp(cfg.transcribeModel, "gemini-3.5-transcribe-live") == 0 ||
        strcmp(cfg.transcribeModel, "models/gemini-3.5-transcribe-live") == 0) {
        copyStr(cfg.transcribeModel, sizeof(cfg.transcribeModel), "gemini-transcribe-live-1");
    }
    if (!isValidModelName(cfg.translateModel)) {
        copyStr(cfg.translateModel, sizeof(cfg.translateModel), "gemini-3.5-flash-lite");
    }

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

void loadDefaults(AppConfig& cfg) {
    memset(&cfg, 0, sizeof(cfg));
    copyStr(cfg.wsEndpoint, sizeof(cfg.wsEndpoint),
            "wss://generativelanguage.googleapis.com/ws/"
            "google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent");
    copyStr(cfg.restEndpoint, sizeof(cfg.restEndpoint),
            "https://generativelanguage.googleapis.com/v1beta/models");
    copyStr(cfg.transcribeModel, sizeof(cfg.transcribeModel), "gemini-transcribe-live-1");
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

    bool migratedLegacyWifi = false;
    for (size_t i = 0; i < MAX_WIFI_SLOTS; ++i) {
        if (!readWifiSlotAtomic(prefs, i, cfg.wifi[i])) {
            // Fall back to legacy v1.1 separate keys for seamless upgrade
            char kSsid[16], kUser[16], kPass[16], kAuth[16];
            snprintf(kSsid, sizeof(kSsid), "wifi_s%u", static_cast<unsigned>(i));
            snprintf(kUser, sizeof(kUser), "wifi_u%u", static_cast<unsigned>(i));
            snprintf(kPass, sizeof(kPass), "wifi_p%u", static_cast<unsigned>(i));
            snprintf(kAuth, sizeof(kAuth), "wifi_a%u", static_cast<unsigned>(i));
            readString(prefs, kSsid, cfg.wifi[i].ssid, sizeof(cfg.wifi[i].ssid), "");
            readString(prefs, kUser, cfg.wifi[i].username, sizeof(cfg.wifi[i].username), "");
            readString(prefs, kPass, cfg.wifi[i].password, sizeof(cfg.wifi[i].password), "");
            cfg.wifi[i].authType = prefs.getUChar(kAuth, static_cast<uint8_t>(WifiAuthType::PSK));
            if (cfg.wifi[i].ssid[0] != '\0') {
                migratedLegacyWifi = true;
            }
        }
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

    bool legacyTxModel = (strcmp(cfg.transcribeModel, "gemini-3.5-transcribe-live") == 0 ||
                          strcmp(cfg.transcribeModel, "models/gemini-3.5-transcribe-live") == 0);
    sanitize(cfg);
    prefs.end();

    if (legacyTxModel || migratedLegacyWifi) {
        if (legacyTxModel) {
            Serial.println("[CFG] Migrated legacy transcribe model to gemini-transcribe-live-1.");
        }
        save(cfg);
    }
    return true;
}

bool save(AppConfig& cfg) {
    sanitize(cfg);

    Preferences prefs;
    if (!prefs.begin(NVS_NS, false)) {
        Serial.println("[CFG] ERROR: Failed to open NVS for write");
        return false;
    }

    bool ok = true;
    for (size_t i = 0; i < MAX_WIFI_SLOTS; ++i) {
        ok &= writeWifiSlotAtomic(prefs, i, cfg.wifi[i]);
    }

    ok &= writeStringChecked(prefs, "api_key", cfg.apiKey);
    ok &= writeUCharChecked(prefs, "auth_mode", cfg.authMode);
    ok &= writeStringChecked(prefs, "ws_ep", cfg.wsEndpoint);
    ok &= writeStringChecked(prefs, "rest_ep", cfg.restEndpoint);
    ok &= writeStringChecked(prefs, "tx_model", cfg.transcribeModel);
    ok &= writeStringChecked(prefs, "tr_model", cfg.translateModel);
    ok &= writeStringChecked(prefs, "vocab", cfg.customVocab);

    ok &= writeUCharChecked(prefs, "dict_mode", cfg.dictationMode);
    ok &= writeUShortChecked(prefs, "type_ms", cfg.typingDelayMs);
    ok &= writeUCharChecked(prefs, "ptt_btn", cfg.pttButton);
    ok &= writeUCharChecked(prefs, "nl_mode", cfg.newlineMode);
    ok &= writeUShortChecked(prefs, "disp_to", cfg.displayTimeoutSec);
    ok &= writeUShortChecked(prefs, "max_rec", cfg.maxRecordSec);
    ok &= writeUShortChecked(prefs, "idle_to", cfg.idleSessionTimeoutSec);
    ok &= writeUCharChecked(prefs, "log_tx", cfg.logTranscripts);
    ok &= writeUCharChecked(prefs, "bright", cfg.displayBrightness);

    prefs.end();
    if (ok) {
        Serial.println("[CFG] Saved configuration to NVS.");
    } else {
        Serial.println("[CFG] ERROR: One or more NVS writes failed!");
    }
    return ok;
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

bool hasUsableWifiSlot(const WifiCredSlot& slot) {
    if (slot.ssid[0] == '\0') return false;
    WifiAuthType auth = static_cast<WifiAuthType>(slot.authType);
    if (auth == WifiAuthType::EAP_PEAP || auth == WifiAuthType::EAP_TTLS) {
        return slot.username[0] != '\0';
    }
    return isValidWifiPsk(slot.password);
}

bool hasAnyWifi(const AppConfig& cfg) {
    for (size_t i = 0; i < MAX_WIFI_SLOTS; ++i) {
        if (hasUsableWifiSlot(cfg.wifi[i])) return true;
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
            const char* authLabel = "PSK";
            if (cfg.wifi[i].authType == static_cast<uint8_t>(WifiAuthType::EAP_PEAP)) {
                authLabel = "EAP-PEAP";
            } else if (cfg.wifi[i].authType == static_cast<uint8_t>(WifiAuthType::EAP_TTLS)) {
                authLabel = "EAP-TTLS";
            } else if (cfg.wifi[i].password[0] == '\0') {
                authLabel = "OPEN";
            }
            Serial.printf("[CFG] WiFi[%u]: ssid='%s' auth=%s user=%s pass=%s usable=%d\n",
                          static_cast<unsigned>(i),
                          cfg.wifi[i].ssid,
                          authLabel,
                          cfg.wifi[i].username[0] ? "<set>" : "<none>",
                          cfg.wifi[i].password[0] ? "<set>" : "<open>",
                          hasUsableWifiSlot(cfg.wifi[i]) ? 1 : 0);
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

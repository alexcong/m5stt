#include "settings_ui.h"

#include <Arduino.h>
#include <M5Cardputer.h>
#include <string.h>

#include "ble_hid.h"
#include "config_manager.h"
#include "hardware.h"
#include "wifi_manager.h"

namespace SettingsUI {

namespace {

// Palette matching DisplayUI (240x135 landscape)
constexpr uint16_t COL_BG      = 0x0841;  // Dark charcoal
constexpr uint16_t COL_HDR_BG  = 0x10A2;  // Sub-header bar
constexpr uint16_t COL_SEL_BG  = 0x1A68;  // Highlighted row (deep teal/blue)
constexpr uint16_t COL_BOX_BG  = 0x1082;  // Input box fill
constexpr uint16_t COL_FG      = TFT_WHITE;
constexpr uint16_t COL_MUTED   = 0x9CF3;  // Light gray
constexpr uint16_t COL_OK      = 0x07E0;  // Green
constexpr uint16_t COL_WARN    = 0xFD20;  // Orange
constexpr uint16_t COL_ERR     = 0xF800;  // Red
constexpr uint16_t COL_ACCENT  = 0x05FF;  // Cyan

constexpr int VISIBLE_ROWS = 5;
constexpr int ROW_Y0 = 38;
constexpr int ROW_H = 16;

enum class Screen : uint8_t {
    ROOT = 0,
    WIFI_MENU,
    WIFI_SCAN,
    WIFI_PICK_SLOT,
    WIFI_SLOT,
    API_MENU,
    DICT_MENU,
    SYS_MENU,
    DEVICE_INFO,
    TEXT_EDIT,
    CONFIRM_DIALOG,
    COUNT
};

enum class EditTarget : uint8_t {
    NONE = 0,
    WIFI_SLOT_SSID,
    WIFI_SLOT_USER,
    WIFI_SLOT_PASS,
    SCAN_ENT_USER,
    SCAN_ENT_PASS,
    SCAN_PSK_PASS,
    API_KEY,
    TRANSCRIBE_MODEL,
    TRANSLATE_MODEL,
    CUSTOM_VOCAB,
    WS_ENDPOINT,
    REST_ENDPOINT
};

enum class ConfirmAction : uint8_t {
    NONE = 0,
    RESET_DEFAULTS,
    CLEAR_WIFI_SLOT,
    REBOOT_DEVICE
};

constexpr uint16_t DIM_TIMEOUT_PRESETS[] = {0, 15, 30, 60, 120, 300, 600};
constexpr size_t NUM_DIM_PRESETS = sizeof(DIM_TIMEOUT_PRESETS) / sizeof(DIM_TIMEOUT_PRESETS[0]);

bool s_active = false;
bool s_dirty = true;
bool s_closeRequested = false;
bool s_apiConfigChanged = false;
bool s_configDirty = false;  // Deferred NVS save for slider/cycle tweaks

Screen s_screen = Screen::ROOT;
Screen s_returnScreen = Screen::ROOT;
int s_sel[static_cast<size_t>(Screen::COUNT)] = {0};

// Active Wi-Fi slot being edited (0..MAX_WIFI_SLOTS-1)
size_t s_wifiSlotIdx = 0;

// Quick-connect from scan state
size_t s_scanTargetSlot = 0;
char s_scanPendingSsid[33] = {0};
char s_scanPendingUser[65] = {0};
bool s_scanPendingOpen = false;
bool s_scanPendingEnterprise = false;

// Text editor state
EditTarget s_editTarget = EditTarget::NONE;
char s_editTitle[40] = {0};
char s_editBuf[512] = {0};
size_t s_editMaxLen = 64;
size_t s_editLen = 0;
size_t s_editCursor = 0;
size_t s_editScroll = 0;
bool s_editSecret = false;
bool s_editReveal = false;
bool s_editHasExistingSecret = false;
bool s_editKeepExisting = false;

// Confirm dialog state
ConfirmAction s_confirmAction = ConfirmAction::NONE;
char s_confirmTitle[32] = {0};
char s_confirmLine1[40] = {0};
char s_confirmLine2[40] = {0};

// Toast notification in footer
char s_toast[48] = {0};
uint16_t s_toastColor = COL_OK;
uint32_t s_toastUntilMs = 0;

// Snapshot for change-driven live refresh (zero periodic flicker)
struct LiveStatusSnapshot {
    bool wifiConn = false;
    bool wifiConnecting = false;
    int rssiBucket = 0;
    bool bleConn = false;
    bool blePairing = false;
    int bleBonds = -1;
    uint32_t heapKb = 0;
    int batPct = -1;
    char ip[20] = {0};
    char ssid[33] = {0};
};

LiveStatusSnapshot s_liveSnap;
uint32_t s_lastStatusPollMs = 0;

void clearEditScratch() {
    memset(s_editBuf, 0, sizeof(s_editBuf));
    s_editLen = 0;
    s_editCursor = 0;
    s_editScroll = 0;
    s_editReveal = false;
    s_editHasExistingSecret = false;
    s_editKeepExisting = false;
}

void setToast(const char* msg, uint16_t color = COL_OK, uint32_t durationMs = 2200UL) {
    strncpy(s_toast, msg ? msg : "", sizeof(s_toast) - 1);
    s_toast[sizeof(s_toast) - 1] = '\0';
    s_toastColor = color;
    s_toastUntilMs = millis() + durationMs;
    s_dirty = true;
}

bool hasActiveToast() {
    return s_toast[0] != '\0' && static_cast<int32_t>(s_toastUntilMs - millis()) > 0;
}

bool saveConfigChecked(AppConfig& cfg, bool showFailToast = true) {
    s_configDirty = false;
    if (!ConfigManager::save(cfg)) {
        if (showFailToast) {
            setToast("ERROR: NVS save failed!", COL_ERR, 3000UL);
        }
        return false;
    }
    return true;
}

void flushDeferredSave(AppConfig& cfg) {
    if (s_configDirty) {
        saveConfigChecked(cfg, true);
    }
}

int& selFor(Screen sc) {
    size_t idx = static_cast<size_t>(sc);
    if (idx >= static_cast<size_t>(Screen::COUNT)) idx = 0;
    return s_sel[idx];
}

void goToScreen(AppConfig& cfg, Screen sc, bool resetCursor = false) {
    if (s_screen != sc) {
        flushDeferredSave(cfg);
    }
    s_screen = sc;
    if (resetCursor) {
        selFor(sc) = 0;
    }
    s_dirty = true;
}

void openTextEdit(EditTarget target, Screen retScreen, const char* title,
                  const char* initialVal, size_t maxLen, bool secret) {
    clearEditScratch();
    s_editTarget = target;
    s_returnScreen = retScreen;
    strncpy(s_editTitle, title ? title : "Edit", sizeof(s_editTitle) - 1);
    s_editTitle[sizeof(s_editTitle) - 1] = '\0';

    if (maxLen >= sizeof(s_editBuf)) {
        maxLen = sizeof(s_editBuf) - 1;
    }
    s_editMaxLen = maxLen;
    s_editSecret = secret;

    if (secret) {
        // Never prefill saved secrets into the editable buffer (prevents Tab-reveal of stored keys)
        s_editHasExistingSecret = (initialVal && initialVal[0] != '\0');
        s_editKeepExisting = s_editHasExistingSecret;
        s_editBuf[0] = '\0';
        s_editLen = 0;
        s_editCursor = 0;
    } else if (initialVal) {
        strncpy(s_editBuf, initialVal, maxLen);
        s_editBuf[maxLen] = '\0';
        s_editLen = strlen(s_editBuf);
        s_editCursor = s_editLen;
    }

    s_screen = Screen::TEXT_EDIT;
    s_dirty = true;
}

void openConfirm(ConfirmAction action, Screen retScreen,
                 const char* title, const char* line1, const char* line2) {
    s_confirmAction = action;
    s_returnScreen = retScreen;
    strncpy(s_confirmTitle, title ? title : "CONFIRM", sizeof(s_confirmTitle) - 1);
    s_confirmTitle[sizeof(s_confirmTitle) - 1] = '\0';
    strncpy(s_confirmLine1, line1 ? line1 : "", sizeof(s_confirmLine1) - 1);
    s_confirmLine1[sizeof(s_confirmLine1) - 1] = '\0';
    strncpy(s_confirmLine2, line2 ? line2 : "", sizeof(s_confirmLine2) - 1);
    s_confirmLine2[sizeof(s_confirmLine2) - 1] = '\0';
    s_screen = Screen::CONFIRM_DIALOG;
    s_dirty = true;
}

// Returns matching slot or first empty slot; returns -1 if all slots are occupied with other SSIDs
int findAutoSlotForSsid(const AppConfig& cfg, const char* ssid) {
    for (size_t i = 0; i < MAX_WIFI_SLOTS; ++i) {
        if (strcmp(cfg.wifi[i].ssid, ssid) == 0) return static_cast<int>(i);
    }
    for (size_t i = 0; i < MAX_WIFI_SLOTS; ++i) {
        if (cfg.wifi[i].ssid[0] == '\0') return static_cast<int>(i);
    }
    return -1;
}

const char* wifiAuthShort(uint8_t authType, bool hasPass) {
    switch (static_cast<WifiAuthType>(authType)) {
        case WifiAuthType::EAP_PEAP: return "User+Pass (EAP)";
        case WifiAuthType::EAP_TTLS: return "User+Pass TTLS-MSv2";
        default: return hasPass ? "Password (PSK)" : "Password/Open";
    }
}

const char* authModeShort(uint8_t m) {
    switch (static_cast<AuthMode>(m)) {
        case AuthMode::API_KEY_QUERY: return "Query (?key=)";
        case AuthMode::API_KEY_HEADER: return "Header";
        case AuthMode::BEARER_TOKEN: return "OAuth Bearer";
        case AuthMode::EPHEMERAL_TOKEN: return "Ephemeral";
        default: return "?";
    }
}

const char* newlineModeShort(uint8_t m) {
    switch (static_cast<NewlineMode>(m)) {
        case NewlineMode::SPACE: return "Space";
        case NewlineMode::SHIFT_ENTER: return "Shift+Enter";
        case NewlineMode::ENTER: return "Enter";
        default: return "Space";
    }
}

void truncateStr(const char* src, char* dst, size_t maxChars) {
    if (!dst || maxChars == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len <= maxChars) {
        memcpy(dst, src, len + 1);
        return;
    }
    if (maxChars <= 2) {
        memcpy(dst, src, maxChars);
        dst[maxChars] = '\0';
        return;
    }
    memcpy(dst, src, maxChars - 2);
    dst[maxChars - 2] = '.';
    dst[maxChars - 1] = '.';
    dst[maxChars] = '\0';
}

bool isMenuUp(const UiKeyEvent& k) {
    return k.type == UiKeyType::UP ||
           (k.type == UiKeyType::CHAR && k.ch == ';') ||
           (k.type == UiKeyType::TAB && k.shift);
}

bool isMenuDown(const UiKeyEvent& k) {
    return k.type == UiKeyType::DOWN ||
           (k.type == UiKeyType::CHAR && k.ch == '.') ||
           (k.type == UiKeyType::TAB && !k.shift);
}

bool isMenuLeft(const UiKeyEvent& k) {
    return k.type == UiKeyType::LEFT || (k.type == UiKeyType::CHAR && k.ch == ',');
}

bool isMenuRight(const UiKeyEvent& k) {
    return k.type == UiKeyType::RIGHT || (k.type == UiKeyType::CHAR && k.ch == '/');
}

// Never repeat Select or Back so holding a key can never cascade through screens or exit Settings
bool isMenuSelect(const UiKeyEvent& k) {
    return !k.isRepeat && (k.type == UiKeyType::ENTER || (k.type == UiKeyType::CHAR && k.ch == ' '));
}

bool isMenuBack(const UiKeyEvent& k) {
    return !k.isRepeat && (k.type == UiKeyType::ESC || k.type == UiKeyType::BACKSPACE);
}

void moveSel(Screen sc, int delta, int count) {
    if (count <= 0) {
        selFor(sc) = 0;
        return;
    }
    int& cur = selFor(sc);
    cur = (cur + delta) % count;
    if (cur < 0) cur += count;
    s_dirty = true;
}

int wifiSlotRowCount(const AppConfig& cfg) {
    WifiAuthType a = static_cast<WifiAuthType>(cfg.wifi[s_wifiSlotIdx].authType);
    bool isEnt = (a == WifiAuthType::EAP_PEAP || a == WifiAuthType::EAP_TTLS);
    return isEnt ? 6 : 5;
}

// Logical row IDs: 0=SSID, 1=Auth, 2=Username (ent only), 3=Password, 4=Connect, 5=Clear
int wifiSlotLogicalRow(const AppConfig& cfg, int visualRow) {
    WifiAuthType a = static_cast<WifiAuthType>(cfg.wifi[s_wifiSlotIdx].authType);
    bool isEnt = (a == WifiAuthType::EAP_PEAP || a == WifiAuthType::EAP_TTLS);
    if (isEnt) return visualRow;
    return (visualRow >= 2) ? (visualRow + 1) : visualRow;
}

void beginScanConnectOnSlot(AppConfig& cfg, size_t slotIdx) {
    s_scanTargetSlot = slotIdx;
    bool sameSsid = (strcmp(cfg.wifi[slotIdx].ssid, s_scanPendingSsid) == 0);

    if (s_scanPendingOpen) {
        WifiCredSlot& sl = cfg.wifi[slotIdx];
        strncpy(sl.ssid, s_scanPendingSsid, sizeof(sl.ssid) - 1);
        sl.ssid[sizeof(sl.ssid) - 1] = '\0';
        sl.username[0] = '\0';
        sl.password[0] = '\0';
        sl.authType = static_cast<uint8_t>(WifiAuthType::PSK);
        if (saveConfigChecked(cfg)) {
            WifiManager::connectSlot(slotIdx);
            setToast("Connecting open Wi-Fi...", COL_OK);
        }
        goToScreen(cfg, Screen::WIFI_MENU);
    } else if (s_scanPendingEnterprise) {
        const char* prevUser = sameSsid ? cfg.wifi[slotIdx].username : "";
        char title[40];
        char shortSsid[24];
        truncateStr(s_scanPendingSsid, shortSsid, 20);
        snprintf(title, sizeof(title), "User: %s", shortSsid);
        openTextEdit(EditTarget::SCAN_ENT_USER, Screen::WIFI_SCAN,
                     title, prevUser, 64, false);
    } else {
        const char* prevPass = sameSsid ? cfg.wifi[slotIdx].password : "";
        char title[40];
        char shortSsid[24];
        truncateStr(s_scanPendingSsid, shortSsid, 20);
        snprintf(title, sizeof(title), "Pass: %s", shortSsid);
        openTextEdit(EditTarget::SCAN_PSK_PASS, Screen::WIFI_SCAN,
                     title, prevPass, 64, true);
    }
}

void commitTextEdit(AppConfig& cfg) {
    switch (s_editTarget) {
        case EditTarget::WIFI_SLOT_SSID: {
            strncpy(cfg.wifi[s_wifiSlotIdx].ssid, s_editBuf, sizeof(cfg.wifi[s_wifiSlotIdx].ssid) - 1);
            cfg.wifi[s_wifiSlotIdx].ssid[sizeof(cfg.wifi[s_wifiSlotIdx].ssid) - 1] = '\0';
            clearEditScratch();
            if (saveConfigChecked(cfg)) {
                setToast("SSID saved", COL_OK);
            }
            goToScreen(cfg, s_returnScreen);
            break;
        }

        case EditTarget::WIFI_SLOT_USER: {
            strncpy(cfg.wifi[s_wifiSlotIdx].username, s_editBuf, sizeof(cfg.wifi[s_wifiSlotIdx].username) - 1);
            cfg.wifi[s_wifiSlotIdx].username[sizeof(cfg.wifi[s_wifiSlotIdx].username) - 1] = '\0';
            clearEditScratch();
            if (saveConfigChecked(cfg)) {
                setToast("Username saved", COL_OK);
            }
            goToScreen(cfg, s_returnScreen);
            break;
        }

        case EditTarget::WIFI_SLOT_PASS: {
            if (s_editKeepExisting) {
                clearEditScratch();
                setToast("Password unchanged", COL_MUTED);
                goToScreen(cfg, s_returnScreen);
                break;
            }
            WifiAuthType auth = static_cast<WifiAuthType>(cfg.wifi[s_wifiSlotIdx].authType);
            if (auth == WifiAuthType::PSK && !ConfigManager::isValidWifiPsk(s_editBuf)) {
                setToast("PSK: empty or 8-63 chars", COL_ERR, 2800UL);
                return;
            }
            strncpy(cfg.wifi[s_wifiSlotIdx].password, s_editBuf, sizeof(cfg.wifi[s_wifiSlotIdx].password) - 1);
            cfg.wifi[s_wifiSlotIdx].password[sizeof(cfg.wifi[s_wifiSlotIdx].password) - 1] = '\0';
            clearEditScratch();
            if (saveConfigChecked(cfg)) {
                setToast(cfg.wifi[s_wifiSlotIdx].password[0] ? "Password saved" : "Password cleared", COL_OK);
            }
            goToScreen(cfg, s_returnScreen);
            break;
        }

        case EditTarget::SCAN_PSK_PASS: {
            WifiCredSlot& sl = cfg.wifi[s_scanTargetSlot];
            const char* effectivePass = s_editKeepExisting ? sl.password : s_editBuf;
            if (!ConfigManager::isValidWifiPsk(effectivePass)) {
                setToast("PSK: empty or 8-63 chars", COL_ERR, 2800UL);
                return;
            }
            strncpy(sl.ssid, s_scanPendingSsid, sizeof(sl.ssid) - 1);
            sl.ssid[sizeof(sl.ssid) - 1] = '\0';
            sl.username[0] = '\0';
            if (!s_editKeepExisting) {
                strncpy(sl.password, s_editBuf, sizeof(sl.password) - 1);
                sl.password[sizeof(sl.password) - 1] = '\0';
            }
            sl.authType = static_cast<uint8_t>(WifiAuthType::PSK);
            clearEditScratch();
            if (saveConfigChecked(cfg)) {
                WifiManager::connectSlot(s_scanTargetSlot);
                setToast("Saved! Connecting Wi-Fi...", COL_OK);
            }
            goToScreen(cfg, Screen::WIFI_MENU);
            break;
        }

        case EditTarget::SCAN_ENT_USER: {
            if (s_editBuf[0] == '\0') {
                setToast("Username required!", COL_ERR);
                return;
            }
            strncpy(s_scanPendingUser, s_editBuf, sizeof(s_scanPendingUser) - 1);
            s_scanPendingUser[sizeof(s_scanPendingUser) - 1] = '\0';
            bool sameSsid = (strcmp(cfg.wifi[s_scanTargetSlot].ssid, s_scanPendingSsid) == 0);
            const char* prevPass = sameSsid ? cfg.wifi[s_scanTargetSlot].password : "";
            char title[40];
            char shortSsid[24];
            truncateStr(s_scanPendingSsid, shortSsid, 20);
            snprintf(title, sizeof(title), "Pass: %s", shortSsid);
            openTextEdit(EditTarget::SCAN_ENT_PASS, Screen::WIFI_SCAN,
                         title, prevPass, 64, true);
            break;
        }

        case EditTarget::SCAN_ENT_PASS: {
            WifiCredSlot& sl = cfg.wifi[s_scanTargetSlot];
            bool sameSsid = (strcmp(sl.ssid, s_scanPendingSsid) == 0);
            strncpy(sl.ssid, s_scanPendingSsid, sizeof(sl.ssid) - 1);
            sl.ssid[sizeof(sl.ssid) - 1] = '\0';
            strncpy(sl.username, s_scanPendingUser, sizeof(sl.username) - 1);
            sl.username[sizeof(sl.username) - 1] = '\0';
            if (!s_editKeepExisting) {
                strncpy(sl.password, s_editBuf, sizeof(sl.password) - 1);
                sl.password[sizeof(sl.password) - 1] = '\0';
            }
            // Only preserve TTLS-MSv2 when updating the same SSID; new SSID defaults to EAP (PEAP/TTLS)
            if (!(sameSsid && sl.authType == static_cast<uint8_t>(WifiAuthType::EAP_TTLS))) {
                sl.authType = static_cast<uint8_t>(WifiAuthType::EAP_PEAP);
            }
            clearEditScratch();
            memset(s_scanPendingUser, 0, sizeof(s_scanPendingUser));
            if (saveConfigChecked(cfg)) {
                WifiManager::connectSlot(s_scanTargetSlot);
                setToast("Connecting EAP (no CA check)", COL_WARN, 2800UL);
            }
            goToScreen(cfg, Screen::WIFI_MENU);
            break;
        }

        case EditTarget::API_KEY: {
            if (s_editKeepExisting) {
                clearEditScratch();
                setToast("API key unchanged", COL_MUTED);
                goToScreen(cfg, s_returnScreen);
                break;
            }
            strncpy(cfg.apiKey, s_editBuf, sizeof(cfg.apiKey) - 1);
            cfg.apiKey[sizeof(cfg.apiKey) - 1] = '\0';
            clearEditScratch();
            if (saveConfigChecked(cfg)) {
                s_apiConfigChanged = true;
                setToast(cfg.apiKey[0] ? "API key saved" : "API key cleared", COL_OK);
            }
            goToScreen(cfg, s_returnScreen);
            break;
        }

        case EditTarget::TRANSCRIBE_MODEL: {
            if (s_editBuf[0] == '\0') {
                strncpy(cfg.transcribeModel, "gemini-transcribe-live-1", sizeof(cfg.transcribeModel) - 1);
            } else {
                if (!ConfigManager::isValidModelName(s_editBuf)) {
                    setToast("Invalid model name chars", COL_ERR, 2800UL);
                    return;
                }
                strncpy(cfg.transcribeModel, s_editBuf, sizeof(cfg.transcribeModel) - 1);
            }
            cfg.transcribeModel[sizeof(cfg.transcribeModel) - 1] = '\0';
            clearEditScratch();
            if (saveConfigChecked(cfg)) {
                s_apiConfigChanged = true;
                setToast("Transcribe model saved", COL_OK);
            }
            goToScreen(cfg, s_returnScreen);
            break;
        }

        case EditTarget::TRANSLATE_MODEL: {
            if (s_editBuf[0] == '\0') {
                strncpy(cfg.translateModel, "gemini-3.5-flash-lite", sizeof(cfg.translateModel) - 1);
            } else {
                if (!ConfigManager::isValidModelName(s_editBuf)) {
                    setToast("Invalid model name chars", COL_ERR, 2800UL);
                    return;
                }
                strncpy(cfg.translateModel, s_editBuf, sizeof(cfg.translateModel) - 1);
            }
            cfg.translateModel[sizeof(cfg.translateModel) - 1] = '\0';
            clearEditScratch();
            if (saveConfigChecked(cfg)) {
                s_apiConfigChanged = true;
                setToast("Translate model saved", COL_OK);
            }
            goToScreen(cfg, s_returnScreen);
            break;
        }

        case EditTarget::CUSTOM_VOCAB: {
            strncpy(cfg.customVocab, s_editBuf, sizeof(cfg.customVocab) - 1);
            cfg.customVocab[sizeof(cfg.customVocab) - 1] = '\0';
            clearEditScratch();
            if (saveConfigChecked(cfg)) {
                s_apiConfigChanged = true;
                setToast("Vocabulary saved", COL_OK);
            }
            goToScreen(cfg, s_returnScreen);
            break;
        }

        case EditTarget::WS_ENDPOINT: {
            if (!ConfigManager::isAllowedGoogleEndpoint(s_editBuf, true)) {
                setToast("Must be wss://*.googleapis.com", COL_ERR, 3000UL);
                return;
            }
            if (strcmp(cfg.wsEndpoint, s_editBuf) != 0) {
                strncpy(cfg.wsEndpoint, s_editBuf, sizeof(cfg.wsEndpoint) - 1);
                cfg.wsEndpoint[sizeof(cfg.wsEndpoint) - 1] = '\0';
                cfg.apiKey[0] = '\0';
                clearEditScratch();
                if (saveConfigChecked(cfg)) {
                    s_apiConfigChanged = true;
                    setToast("WS ep saved (re-enter key)", COL_WARN, 3000UL);
                }
            } else {
                clearEditScratch();
                setToast("Unchanged", COL_MUTED);
            }
            goToScreen(cfg, s_returnScreen);
            break;
        }

        case EditTarget::REST_ENDPOINT: {
            if (!ConfigManager::isAllowedGoogleEndpoint(s_editBuf, false)) {
                setToast("Must be https://*.googleapis.com", COL_ERR, 3000UL);
                return;
            }
            if (strcmp(cfg.restEndpoint, s_editBuf) != 0) {
                strncpy(cfg.restEndpoint, s_editBuf, sizeof(cfg.restEndpoint) - 1);
                cfg.restEndpoint[sizeof(cfg.restEndpoint) - 1] = '\0';
                cfg.apiKey[0] = '\0';
                clearEditScratch();
                if (saveConfigChecked(cfg)) {
                    s_apiConfigChanged = true;
                    setToast("REST ep saved (re-enter key)", COL_WARN, 3000UL);
                }
            } else {
                clearEditScratch();
                setToast("Unchanged", COL_MUTED);
            }
            goToScreen(cfg, s_returnScreen);
            break;
        }

        default:
            clearEditScratch();
            goToScreen(cfg, s_returnScreen);
            break;
    }
}

void handleTextEditKey(AppConfig& cfg, const UiKeyEvent& k) {
    switch (k.type) {
        case UiKeyType::ESC:
            if (!k.isRepeat) {
                clearEditScratch();
                memset(s_scanPendingUser, 0, sizeof(s_scanPendingUser));
                goToScreen(cfg, s_returnScreen);
            }
            break;

        case UiKeyType::ENTER:
            if (!k.isRepeat) {
                commitTextEdit(cfg);
            }
            break;

        case UiKeyType::TAB:
            if (!k.isRepeat && s_editSecret) {
                s_editReveal = !s_editReveal;
                s_dirty = true;
            }
            break;

        case UiKeyType::CLEAR_LINE:
            if (!k.isRepeat) {
                s_editBuf[0] = '\0';
                s_editLen = 0;
                s_editCursor = 0;
                s_editScroll = 0;
                if (s_editKeepExisting) {
                    s_editKeepExisting = false;
                    setToast("Enter will clear saved secret", COL_WARN, 2000UL);
                }
                s_dirty = true;
            }
            break;

        case UiKeyType::LEFT:
            if (s_editCursor > 0) {
                s_editCursor--;
                s_dirty = true;
            }
            break;

        case UiKeyType::RIGHT:
            if (s_editCursor < s_editLen) {
                s_editCursor++;
                s_dirty = true;
            }
            break;

        case UiKeyType::BACKSPACE:
            if (s_editCursor > 0) {
                memmove(s_editBuf + s_editCursor - 1, s_editBuf + s_editCursor, s_editLen - s_editCursor + 1);
                s_editCursor--;
                s_editLen--;
                s_dirty = true;
            }
            break;

        case UiKeyType::DEL:
            if (s_editCursor < s_editLen) {
                memmove(s_editBuf + s_editCursor, s_editBuf + s_editCursor + 1, s_editLen - s_editCursor);
                s_editLen--;
                s_dirty = true;
            }
            break;

        case UiKeyType::CHAR:
            if (s_editLen < s_editMaxLen && k.ch >= 0x20 && k.ch <= 0x7E) {
                s_editKeepExisting = false;
                memmove(s_editBuf + s_editCursor + 1, s_editBuf + s_editCursor, s_editLen - s_editCursor + 1);
                s_editBuf[s_editCursor] = k.ch;
                s_editCursor++;
                s_editLen++;
                s_dirty = true;
            }
            break;

        default:
            break;
    }
}

void handleConfirmKey(AppConfig& cfg, const UiKeyEvent& k) {
    if (k.isRepeat) return;

    if (k.type == UiKeyType::ESC || k.type == UiKeyType::BACKSPACE ||
        (k.type == UiKeyType::CHAR && (k.ch == 'n' || k.ch == 'N'))) {
        goToScreen(cfg, s_returnScreen);
        return;
    }
    if (k.type == UiKeyType::ENTER || (k.type == UiKeyType::CHAR && (k.ch == 'y' || k.ch == 'Y'))) {
        ConfirmAction act = s_confirmAction;
        s_confirmAction = ConfirmAction::NONE;
        if (act == ConfirmAction::RESET_DEFAULTS) {
            bool ok = ConfigManager::resetDefaults(cfg);
            s_configDirty = false;
            Hardware::setBrightness(cfg.displayBrightness);
            s_apiConfigChanged = true;
            WifiManager::disconnect();
            setToast(ok ? "Reset to defaults!" : "Reset NVS write failed!",
                     ok ? COL_WARN : COL_ERR, 2500UL);
            goToScreen(cfg, Screen::ROOT, true);
        } else if (act == ConfirmAction::CLEAR_WIFI_SLOT) {
            bool wasActive = (cfg.wifi[s_wifiSlotIdx].ssid[0] != '\0') &&
                             (strcmp(WifiManager::currentSsid(), cfg.wifi[s_wifiSlotIdx].ssid) == 0);
            memset(&cfg.wifi[s_wifiSlotIdx], 0, sizeof(cfg.wifi[s_wifiSlotIdx]));
            bool ok = saveConfigChecked(cfg);
            if (wasActive || !ConfigManager::hasAnyWifi(cfg)) {
                WifiManager::requestReconnect();  // Disconnects active STA; reconnects only if another slot exists
            }
            if (ok) {
                setToast("Wi-Fi slot cleared", COL_WARN);
            }
            goToScreen(cfg, Screen::WIFI_MENU);
        } else if (act == ConfirmAction::REBOOT_DEVICE) {
            flushDeferredSave(cfg);
            Serial.println("[UI] Rebooting per user confirmation...");
            delay(80);
            ESP.restart();
        } else {
            goToScreen(cfg, s_returnScreen);
        }
    }
}

void handleRootKey(AppConfig& cfg, const UiKeyEvent& k) {
    constexpr int COUNT = 8;
    if (isMenuUp(k)) {
        moveSel(Screen::ROOT, -1, COUNT);
    } else if (isMenuDown(k)) {
        moveSel(Screen::ROOT, 1, COUNT);
    } else if (isMenuBack(k)) {
        s_closeRequested = true;
    } else if (isMenuSelect(k) || (!k.isRepeat && isMenuRight(k))) {
        switch (selFor(Screen::ROOT)) {
            case 0: goToScreen(cfg, Screen::WIFI_MENU); break;
            case 1: goToScreen(cfg, Screen::API_MENU); break;
            case 2: goToScreen(cfg, Screen::DICT_MENU); break;
            case 3: goToScreen(cfg, Screen::SYS_MENU); break;
            case 4:
                BleHid::openPairingWindow(60000UL);
                setToast("BLE pairing open (60s)", COL_ACCENT);
                break;
            case 5: goToScreen(cfg, Screen::DEVICE_INFO); break;
            case 6:
                openConfirm(ConfirmAction::RESET_DEFAULTS, Screen::ROOT,
                            "RESET DEFAULTS?", "Clears Wi-Fi, API key & settings.", "Cannot be undone.");
                break;
            case 7:
                s_closeRequested = true;
                break;
            default: break;
        }
    }
}

void handleWifiMenuKey(AppConfig& cfg, const UiKeyEvent& k) {
    constexpr int COUNT = 6;
    if (isMenuUp(k)) {
        moveSel(Screen::WIFI_MENU, -1, COUNT);
    } else if (isMenuDown(k)) {
        moveSel(Screen::WIFI_MENU, 1, COUNT);
    } else if (isMenuBack(k) || (!k.isRepeat && isMenuLeft(k))) {
        goToScreen(cfg, Screen::ROOT);
    } else if (isMenuSelect(k) || (!k.isRepeat && isMenuRight(k))) {
        int sel = selFor(Screen::WIFI_MENU);
        if (sel == 0) {
            goToScreen(cfg, Screen::WIFI_SCAN, true);
            if (!WifiManager::startScan()) {
                setToast("Wi-Fi scan failed", COL_ERR);
            }
        } else if (sel >= 1 && sel <= static_cast<int>(MAX_WIFI_SLOTS)) {
            s_wifiSlotIdx = static_cast<size_t>(sel - 1);
            goToScreen(cfg, Screen::WIFI_SLOT, true);
        } else if (sel == 4) {
            if (!ConfigManager::hasAnyWifi(cfg)) {
                setToast("No usable Wi-Fi slot", COL_WARN);
            } else {
                WifiManager::requestReconnect();
                setToast("Reconnecting Wi-Fi...", COL_ACCENT);
            }
        }
    }
}

void handleWifiScanKey(AppConfig& cfg, const UiKeyEvent& k) {
    if (isMenuBack(k) || (!k.isRepeat && isMenuLeft(k))) {
        WifiManager::cancelScan();
        goToScreen(cfg, Screen::WIFI_MENU);
        return;
    }
    if (WifiManager::isScanning()) return;

    int netCount = static_cast<int>(WifiManager::scanResultCount());
    int totalRows = netCount + 1;  // Last row is [Rescan Networks]

    if (isMenuUp(k)) {
        moveSel(Screen::WIFI_SCAN, -1, totalRows);
    } else if (isMenuDown(k)) {
        moveSel(Screen::WIFI_SCAN, 1, totalRows);
    } else if (isMenuSelect(k) || (!k.isRepeat && isMenuRight(k))) {
        int sel = selFor(Screen::WIFI_SCAN);
        if (sel >= netCount) {
            selFor(Screen::WIFI_SCAN) = 0;
            if (!WifiManager::startScan()) {
                setToast("Scan failed", COL_ERR);
            }
            s_dirty = true;
            return;
        }
        const WifiScanEntry& entry = WifiManager::scanResults()[sel];
        strncpy(s_scanPendingSsid, entry.ssid, sizeof(s_scanPendingSsid) - 1);
        s_scanPendingSsid[sizeof(s_scanPendingSsid) - 1] = '\0';
        s_scanPendingOpen = entry.isOpen;
        s_scanPendingEnterprise = entry.isEnterprise;

        int autoSlot = findAutoSlotForSsid(cfg, entry.ssid);
        if (autoSlot >= 0) {
            beginScanConnectOnSlot(cfg, static_cast<size_t>(autoSlot));
        } else {
            // All 3 slots occupied with different networks: ask user which one to overwrite
            goToScreen(cfg, Screen::WIFI_PICK_SLOT, true);
        }
    }
}

void handleWifiPickSlotKey(AppConfig& cfg, const UiKeyEvent& k) {
    constexpr int COUNT = static_cast<int>(MAX_WIFI_SLOTS);
    if (isMenuUp(k)) {
        moveSel(Screen::WIFI_PICK_SLOT, -1, COUNT);
    } else if (isMenuDown(k)) {
        moveSel(Screen::WIFI_PICK_SLOT, 1, COUNT);
    } else if (isMenuBack(k) || (!k.isRepeat && isMenuLeft(k))) {
        goToScreen(cfg, Screen::WIFI_SCAN);
    } else if (isMenuSelect(k) || (!k.isRepeat && isMenuRight(k))) {
        size_t chosen = static_cast<size_t>(selFor(Screen::WIFI_PICK_SLOT));
        if (chosen < MAX_WIFI_SLOTS) {
            beginScanConnectOnSlot(cfg, chosen);
        }
    }
}

void handleWifiSlotKey(AppConfig& cfg, const UiKeyEvent& k) {
    WifiCredSlot& sl = cfg.wifi[s_wifiSlotIdx];
    int count = wifiSlotRowCount(cfg);
    if (selFor(Screen::WIFI_SLOT) >= count) {
        selFor(Screen::WIFI_SLOT) = count - 1;
    }

    if (isMenuUp(k)) {
        moveSel(Screen::WIFI_SLOT, -1, count);
        return;
    }
    if (isMenuDown(k)) {
        moveSel(Screen::WIFI_SLOT, 1, count);
        return;
    }
    if (isMenuBack(k)) {
        goToScreen(cfg, Screen::WIFI_MENU);
        return;
    }

    int logical = wifiSlotLogicalRow(cfg, selFor(Screen::WIFI_SLOT));

    if (logical == 1 && !k.isRepeat && (isMenuLeft(k) || isMenuRight(k) || isMenuSelect(k))) {
        int delta = isMenuLeft(k) ? -1 : 1;
        int next = (static_cast<int>(sl.authType) + delta + 3) % 3;
        sl.authType = static_cast<uint8_t>(next);
        s_configDirty = true;
        s_dirty = true;
        return;
    }
    if (!k.isRepeat && isMenuLeft(k)) {
        goToScreen(cfg, Screen::WIFI_MENU);
        return;
    }
    if (!isMenuSelect(k) && !(!k.isRepeat && isMenuRight(k))) return;

    switch (logical) {
        case 0:
            flushDeferredSave(cfg);
            openTextEdit(EditTarget::WIFI_SLOT_SSID, Screen::WIFI_SLOT,
                         "Wi-Fi SSID", sl.ssid, 32, false);
            break;
        case 2:
            flushDeferredSave(cfg);
            openTextEdit(EditTarget::WIFI_SLOT_USER, Screen::WIFI_SLOT,
                         "Enterprise Username", sl.username, 64, false);
            break;
        case 3:
            flushDeferredSave(cfg);
            openTextEdit(EditTarget::WIFI_SLOT_PASS, Screen::WIFI_SLOT,
                         "Wi-Fi Password", sl.password, 64, true);
            break;
        case 4: {
            if (sl.ssid[0] == '\0') {
                setToast("Enter SSID first!", COL_ERR);
                return;
            }
            WifiAuthType a = static_cast<WifiAuthType>(sl.authType);
            if (a == WifiAuthType::EAP_PEAP || a == WifiAuthType::EAP_TTLS) {
                if (sl.username[0] == '\0') {
                    setToast("Enter Username for EAP!", COL_ERR);
                    return;
                }
            } else if (!ConfigManager::isValidWifiPsk(sl.password)) {
                setToast("PSK must be 8-63 chars!", COL_ERR);
                return;
            }
            if (saveConfigChecked(cfg)) {
                if (WifiManager::connectSlot(s_wifiSlotIdx)) {
                    setToast((a == WifiAuthType::PSK) ? "Connecting slot..." : "Connecting EAP (no CA check)",
                             (a == WifiAuthType::PSK) ? COL_OK : COL_WARN, 2500UL);
                } else {
                    setToast("Wi-Fi connect failed!", COL_ERR);
                }
            }
            goToScreen(cfg, Screen::WIFI_MENU);
            break;
        }
        case 5: {
            char msg[40];
            snprintf(msg, sizeof(msg), "Erase Wi-Fi Slot %u?", static_cast<unsigned>(s_wifiSlotIdx + 1));
            openConfirm(ConfirmAction::CLEAR_WIFI_SLOT, Screen::WIFI_SLOT,
                        "CLEAR WIFI SLOT?", msg, sl.ssid[0] ? sl.ssid : "(empty)");
            break;
        }
        default: break;
    }
}

void handleApiMenuKey(AppConfig& cfg, const UiKeyEvent& k) {
    constexpr int COUNT = 7;
    if (isMenuUp(k)) {
        moveSel(Screen::API_MENU, -1, COUNT);
        return;
    }
    if (isMenuDown(k)) {
        moveSel(Screen::API_MENU, 1, COUNT);
        return;
    }
    if (isMenuBack(k)) {
        goToScreen(cfg, Screen::ROOT);
        return;
    }

    int sel = selFor(Screen::API_MENU);
    if (sel == 1 && !k.isRepeat && (isMenuLeft(k) || isMenuRight(k) || isMenuSelect(k))) {
        int delta = isMenuLeft(k) ? -1 : 1;
        cfg.authMode = static_cast<uint8_t>((static_cast<int>(cfg.authMode) + delta + 4) % 4);
        s_configDirty = true;
        s_apiConfigChanged = true;
        s_dirty = true;
        return;
    }
    if (!k.isRepeat && isMenuLeft(k)) {
        goToScreen(cfg, Screen::ROOT);
        return;
    }
    if (!isMenuSelect(k) && !(!k.isRepeat && isMenuRight(k))) return;

    flushDeferredSave(cfg);
    switch (sel) {
        case 0:
            openTextEdit(EditTarget::API_KEY, Screen::API_MENU,
                         "Google API Key / Token", cfg.apiKey, sizeof(cfg.apiKey) - 1, true);
            break;
        case 2:
            openTextEdit(EditTarget::TRANSCRIBE_MODEL, Screen::API_MENU,
                         "Transcribe Model", cfg.transcribeModel, sizeof(cfg.transcribeModel) - 1, false);
            break;
        case 3:
            openTextEdit(EditTarget::TRANSLATE_MODEL, Screen::API_MENU,
                         "Translate Model", cfg.translateModel, sizeof(cfg.translateModel) - 1, false);
            break;
        case 4:
            openTextEdit(EditTarget::CUSTOM_VOCAB, Screen::API_MENU,
                         "Custom Vocabulary (CSV)", cfg.customVocab, sizeof(cfg.customVocab) - 1, false);
            break;
        case 5:
            openTextEdit(EditTarget::WS_ENDPOINT, Screen::API_MENU,
                         "WebSocket Endpoint", cfg.wsEndpoint, sizeof(cfg.wsEndpoint) - 1, false);
            break;
        case 6:
            openTextEdit(EditTarget::REST_ENDPOINT, Screen::API_MENU,
                         "REST Endpoint", cfg.restEndpoint, sizeof(cfg.restEndpoint) - 1, false);
            break;
        default: break;
    }
}

void handleDictMenuKey(AppConfig& cfg, const UiKeyEvent& k) {
    constexpr int COUNT = 6;
    if (isMenuUp(k)) {
        moveSel(Screen::DICT_MENU, -1, COUNT);
        return;
    }
    if (isMenuDown(k)) {
        moveSel(Screen::DICT_MENU, 1, COUNT);
        return;
    }
    if (isMenuBack(k)) {
        goToScreen(cfg, Screen::ROOT);
        return;
    }

    int sel = selFor(Screen::DICT_MENU);
    bool isNumericRow = (sel == 2 || sel == 4 || sel == 5);
    if (!isNumericRow && k.isRepeat) return;

    int delta = 0;
    if (isMenuLeft(k)) delta = -1;
    else if (isMenuRight(k) || isMenuSelect(k)) delta = 1;
    else return;

    switch (sel) {
        case 0:
            cfg.dictationMode = (cfg.dictationMode == 0) ? 1 : 0;
            s_apiConfigChanged = true;
            break;
        case 1:
            cfg.pttButton = (cfg.pttButton == 0) ? 1 : 0;
            break;
        case 2: {
            int v = static_cast<int>(cfg.typingDelayMs) + delta * 2;
            if (v < 4) v = 4;
            if (v > 80) v = 80;
            cfg.typingDelayMs = static_cast<uint16_t>(v);
            break;
        }
        case 3:
            cfg.newlineMode = static_cast<uint8_t>((static_cast<int>(cfg.newlineMode) + delta + 3) % 3);
            break;
        case 4: {
            int v = static_cast<int>(cfg.maxRecordSec) + delta * 10;
            if (v < 10) v = 10;
            if (v > 300) v = 300;
            cfg.maxRecordSec = static_cast<uint16_t>(v);
            break;
        }
        case 5: {
            int v = static_cast<int>(cfg.idleSessionTimeoutSec) + delta * 15;
            if (v < 15) v = 15;
            if (v > 540) v = 540;
            cfg.idleSessionTimeoutSec = static_cast<uint16_t>(v);
            break;
        }
        default: return;
    }
    s_configDirty = true;  // Deferred save when leaving screen or closing Settings (no flash wear)
    s_dirty = true;
}

void handleSysMenuKey(AppConfig& cfg, const UiKeyEvent& k) {
    constexpr int COUNT = 4;
    if (isMenuUp(k)) {
        moveSel(Screen::SYS_MENU, -1, COUNT);
        return;
    }
    if (isMenuDown(k)) {
        moveSel(Screen::SYS_MENU, 1, COUNT);
        return;
    }
    if (isMenuBack(k)) {
        goToScreen(cfg, Screen::ROOT);
        return;
    }

    int sel = selFor(Screen::SYS_MENU);
    if (sel == 3) {
        if (isMenuSelect(k) || (!k.isRepeat && isMenuRight(k))) {
            openConfirm(ConfirmAction::REBOOT_DEVICE, Screen::SYS_MENU,
                        "REBOOT DEVICE?", "Restart Cardputer ADV now?", "");
        } else if (!k.isRepeat && isMenuLeft(k)) {
            goToScreen(cfg, Screen::ROOT);
        }
        return;
    }

    if (sel != 0 && k.isRepeat) return;

    int delta = 0;
    if (isMenuLeft(k)) delta = -1;
    else if (isMenuRight(k) || isMenuSelect(k)) delta = 1;
    else return;

    if (sel == 0) {
        int v = static_cast<int>(cfg.displayBrightness) + delta * 15;
        if (v < 20) v = 20;
        if (v > 255) v = 255;
        cfg.displayBrightness = static_cast<uint8_t>(v);
        Hardware::setBrightness(cfg.displayBrightness);
        s_configDirty = true;
        s_dirty = true;
    } else if (sel == 1) {
        size_t idx = 0;
        for (size_t i = 0; i < NUM_DIM_PRESETS; ++i) {
            if (cfg.displayTimeoutSec <= DIM_TIMEOUT_PRESETS[i]) {
                idx = i;
                break;
            }
            idx = NUM_DIM_PRESETS - 1;
        }
        int next = (static_cast<int>(idx) + delta + static_cast<int>(NUM_DIM_PRESETS)) %
                   static_cast<int>(NUM_DIM_PRESETS);
        cfg.displayTimeoutSec = DIM_TIMEOUT_PRESETS[next];
        s_configDirty = true;
        s_dirty = true;
    } else if (sel == 2) {
        cfg.logTranscripts = cfg.logTranscripts ? 0 : 1;
        s_configDirty = true;
        s_dirty = true;
    }
}

void drawSubHeader(const char* title, const char* rightTag = nullptr) {
    auto& d = M5Cardputer.Display;
    d.fillRect(0, 20, 240, 16, COL_HDR_BG);
    d.setTextSize(1);
    d.setTextDatum(TL_DATUM);
    d.setTextColor(COL_ACCENT, COL_HDR_BG);
    d.drawString(title, 6, 24);
    if (rightTag && rightTag[0]) {
        d.setTextDatum(TR_DATUM);
        d.setTextColor(COL_MUTED, COL_HDR_BG);
        d.drawString(rightTag, 234, 24);
        d.setTextDatum(TL_DATUM);
    }
    d.drawFastHLine(0, 36, 240, COL_SEL_BG);
}

void drawFooter(const char* defaultHint) {
    auto& d = M5Cardputer.Display;
    d.fillRect(0, 120, 240, 15, COL_HDR_BG);
    d.drawFastHLine(0, 119, 240, COL_SEL_BG);
    d.setTextSize(1);
    d.setTextDatum(TL_DATUM);
    if (hasActiveToast()) {
        d.setTextColor(s_toastColor, COL_HDR_BG);
        d.drawString(s_toast, 6, 124);
    } else {
        d.setTextColor(COL_MUTED, COL_HDR_BG);
        d.drawString(defaultHint, 6, 124);
    }
}

struct MenuRow {
    char label[24];
    char value[22];
    uint16_t valueColor;
};

void drawMenuList(const MenuRow* rows, int count, int selected) {
    auto& d = M5Cardputer.Display;
    d.fillRect(0, 37, 240, 82, COL_BG);
    d.setTextSize(1);

    if (selected < 0) selected = 0;
    if (selected >= count && count > 0) selected = count - 1;

    int top = 0;
    if (selected >= VISIBLE_ROWS) {
        top = selected - VISIBLE_ROWS + 1;
    }

    int drawN = (count - top < VISIBLE_ROWS) ? (count - top) : VISIBLE_ROWS;
    for (int i = 0; i < drawN; ++i) {
        int idx = top + i;
        int y = ROW_Y0 + i * ROW_H;
        bool isSel = (idx == selected);
        uint16_t bg = isSel ? COL_SEL_BG : COL_BG;

        d.fillRect(0, y, 235, ROW_H - 1, bg);
        if (isSel) {
            d.fillRect(0, y, 3, ROW_H - 1, COL_ACCENT);
        }

        d.setTextDatum(TL_DATUM);
        d.setTextColor(isSel ? COL_FG : COL_MUTED, bg);
        d.drawString(rows[idx].label, 7, y + 4);

        if (rows[idx].value[0] != '\0') {
            d.setTextDatum(TR_DATUM);
            d.setTextColor(rows[idx].valueColor, bg);
            d.drawString(rows[idx].value, 232, y + 4);
            d.setTextDatum(TL_DATUM);
        }
    }

    if (count > VISIBLE_ROWS) {
        int trackH = 78;
        int thumbH = (trackH * VISIBLE_ROWS) / count;
        if (thumbH < 10) thumbH = 10;
        int maxTop = count - VISIBLE_ROWS;
        int thumbY = 39 + ((trackH - thumbH) * top) / maxTop;
        d.fillRect(237, 39, 2, trackH, COL_HDR_BG);
        d.fillRect(237, thumbY, 2, thumbH, COL_ACCENT);
    }
}

void renderRoot(const AppConfig& cfg) {
    drawSubHeader("SETTINGS", "Fn+S:Exit");
    MenuRow rows[8];

    strncpy(rows[0].label, "Wi-Fi Networks", sizeof(rows[0].label));
    if (WifiManager::isConnected()) {
        truncateStr(WifiManager::currentSsid(), rows[0].value, 16);
        rows[0].valueColor = COL_OK;
    } else if (WifiManager::isConnecting()) {
        strncpy(rows[0].value, "Connecting..", sizeof(rows[0].value));
        rows[0].valueColor = COL_WARN;
    } else {
        strncpy(rows[0].value, ConfigManager::hasAnyWifi(cfg) ? "Offline" : "Not set", sizeof(rows[0].value));
        rows[0].valueColor = COL_WARN;
    }

    strncpy(rows[1].label, "API & Models", sizeof(rows[1].label));
    strncpy(rows[1].value, cfg.apiKey[0] ? "Key:OK >" : "No Key >", sizeof(rows[1].value));
    rows[1].valueColor = cfg.apiKey[0] ? COL_OK : COL_ERR;

    strncpy(rows[2].label, "Dictation", sizeof(rows[2].label));
    snprintf(rows[2].value, sizeof(rows[2].value), "%s >",
             dictationModeShort(static_cast<DictationMode>(cfg.dictationMode)));
    rows[2].valueColor = COL_ACCENT;

    strncpy(rows[3].label, "Display & System", sizeof(rows[3].label));
    snprintf(rows[3].value, sizeof(rows[3].value), "Br:%u >", static_cast<unsigned>(cfg.displayBrightness));
    rows[3].valueColor = COL_FG;

    strncpy(rows[4].label, "BLE Pairing (60s)", sizeof(rows[4].label));
    if (BleHid::isPairingWindowOpen()) {
        strncpy(rows[4].value, "OPEN", sizeof(rows[4].value));
        rows[4].valueColor = COL_WARN;
    } else {
        snprintf(rows[4].value, sizeof(rows[4].value), "Bonds:%d", BleHid::bondedDeviceCount());
        rows[4].valueColor = COL_ACCENT;
    }

    strncpy(rows[5].label, "Device Info", sizeof(rows[5].label));
    strncpy(rows[5].value, "v" M5STT_FW_VERSION " >", sizeof(rows[5].value));
    rows[5].valueColor = COL_MUTED;

    strncpy(rows[6].label, "Reset Defaults", sizeof(rows[6].label));
    strncpy(rows[6].value, "!", sizeof(rows[6].value));
    rows[6].valueColor = COL_ERR;

    strncpy(rows[7].label, "Exit Settings", sizeof(rows[7].label));
    rows[7].value[0] = '\0';
    rows[7].valueColor = COL_FG;

    drawMenuList(rows, 8, selFor(Screen::ROOT));
    drawFooter(";/.:Nav  Enter:Open  Esc:Exit");
}

void renderWifiMenu(const AppConfig& cfg) {
    char tag[20];
    if (WifiManager::isConnected()) {
        snprintf(tag, sizeof(tag), "%ddBm", WifiManager::rssi());
    } else if (WifiManager::isConnecting()) {
        strncpy(tag, "Joining..", sizeof(tag));
    } else {
        strncpy(tag, "Offline", sizeof(tag));
    }
    drawSubHeader("WIFI SETTINGS", tag);

    MenuRow rows[6];
    strncpy(rows[0].label, "Scan & Connect", sizeof(rows[0].label));
    strncpy(rows[0].value, "Scan >", sizeof(rows[0].value));
    rows[0].valueColor = COL_ACCENT;

    for (size_t i = 0; i < MAX_WIFI_SLOTS; ++i) {
        snprintf(rows[1 + i].label, sizeof(rows[1 + i].label), "Slot %u", static_cast<unsigned>(i + 1));
        if (cfg.wifi[i].ssid[0] != '\0') {
            bool isEnt = (cfg.wifi[i].authType == static_cast<uint8_t>(WifiAuthType::EAP_PEAP) ||
                          cfg.wifi[i].authType == static_cast<uint8_t>(WifiAuthType::EAP_TTLS));
            bool active = WifiManager::isConnected() &&
                          strcmp(WifiManager::currentSsid(), cfg.wifi[i].ssid) == 0;
            bool usable = ConfigManager::hasUsableWifiSlot(cfg.wifi[i]);
            char shortSsid[16];
            truncateStr(cfg.wifi[i].ssid, shortSsid, 13);
            snprintf(rows[1 + i].value, sizeof(rows[1 + i].value), "%s%s%s",
                     active ? "*" : "",
                     shortSsid,
                     isEnt ? (usable ? "[E]" : "[!]") : "");
            rows[1 + i].valueColor = active ? COL_OK : (usable ? COL_FG : COL_ERR);
        } else {
            strncpy(rows[1 + i].value, "<Empty>", sizeof(rows[1 + i].value));
            rows[1 + i].valueColor = COL_MUTED;
        }
    }

    strncpy(rows[4].label, "Reconnect Now", sizeof(rows[4].label));
    rows[4].value[0] = '\0';
    rows[4].valueColor = COL_ACCENT;

    strncpy(rows[5].label, "IP Status", sizeof(rows[5].label));
    if (WifiManager::isConnected()) {
        truncateStr(WifiManager::localIp(), rows[5].value, 18);
        rows[5].valueColor = COL_OK;
    } else if (WifiManager::isConnecting()) {
        strncpy(rows[5].value, "Connecting...", sizeof(rows[5].value));
        rows[5].valueColor = COL_WARN;
    } else {
        strncpy(rows[5].value, "Disconnected", sizeof(rows[5].value));
        rows[5].valueColor = COL_MUTED;
    }

    drawMenuList(rows, 6, selFor(Screen::WIFI_MENU));
    drawFooter(";/.:Nav  Enter:Sel  Esc:Back");
}

void renderWifiScan() {
    auto& d = M5Cardputer.Display;
    if (WifiManager::isScanning()) {
        drawSubHeader("WIFI > SCANNING...", "");
        d.fillRect(0, 37, 240, 82, COL_BG);
        d.setTextSize(1);
        d.setTextDatum(TL_DATUM);
        d.setTextColor(COL_ACCENT, COL_BG);
        d.drawString("Scanning nearby 2.4GHz networks...", 12, 62);
        d.setTextColor(COL_MUTED, COL_BG);
        d.drawString("Supports Password & User+Pass (EAP)", 12, 82);
        drawFooter("Esc / Backspace: Cancel scan");
        return;
    }

    size_t n = WifiManager::scanResultCount();
    char tag[16];
    if (WifiManager::scanFailed()) {
        strncpy(tag, "FAILED", sizeof(tag));
    } else {
        snprintf(tag, sizeof(tag), "%u found", static_cast<unsigned>(n));
    }
    drawSubHeader("WIFI > SELECT SSID", tag);

    MenuRow rows[WifiManager::MAX_SCAN_RESULTS + 1];
    const WifiScanEntry* list = WifiManager::scanResults();
    for (size_t i = 0; i < n; ++i) {
        truncateStr(list[i].ssid, rows[i].label, 20);
        const char* sec = list[i].isEnterprise ? "ENT" : (list[i].isOpen ? "OPN" : "WPA");
        snprintf(rows[i].value, sizeof(rows[i].value), "%s %d", sec, static_cast<int>(list[i].rssi));
        rows[i].valueColor = list[i].isEnterprise ? COL_WARN : (list[i].isOpen ? COL_OK : COL_ACCENT);
    }
    strncpy(rows[n].label, WifiManager::scanFailed() ? "[Scan Failed - Rescan]" : "[Rescan Networks]",
            sizeof(rows[n].label));
    rows[n].value[0] = '\0';
    rows[n].valueColor = WifiManager::scanFailed() ? COL_ERR : COL_ACCENT;

    drawMenuList(rows, static_cast<int>(n + 1), selFor(Screen::WIFI_SCAN));
    drawFooter("Enter:Connect  ENT=User+Pass");
}

void renderWifiPickSlot(const AppConfig& cfg) {
    drawSubHeader("REPLACE WHICH SLOT?", "All full");
    MenuRow rows[MAX_WIFI_SLOTS];
    for (size_t i = 0; i < MAX_WIFI_SLOTS; ++i) {
        snprintf(rows[i].label, sizeof(rows[i].label), "Replace Slot %u", static_cast<unsigned>(i + 1));
        truncateStr(cfg.wifi[i].ssid[0] ? cfg.wifi[i].ssid : "<Empty>", rows[i].value, 16);
        rows[i].valueColor = COL_WARN;
    }
    drawMenuList(rows, static_cast<int>(MAX_WIFI_SLOTS), selFor(Screen::WIFI_PICK_SLOT));
    drawFooter("Enter:Overwrite  Esc:Cancel");
}

void renderWifiSlot(const AppConfig& cfg) {
    char hdr[28];
    snprintf(hdr, sizeof(hdr), "WIFI > SLOT %u", static_cast<unsigned>(s_wifiSlotIdx + 1));
    drawSubHeader(hdr, "");

    const WifiCredSlot& sl = cfg.wifi[s_wifiSlotIdx];
    bool isEnt = (sl.authType == static_cast<uint8_t>(WifiAuthType::EAP_PEAP) ||
                  sl.authType == static_cast<uint8_t>(WifiAuthType::EAP_TTLS));

    MenuRow rows[6];
    int r = 0;

    strncpy(rows[r].label, "SSID", sizeof(rows[r].label));
    if (sl.ssid[0]) {
        truncateStr(sl.ssid, rows[r].value, 18);
        rows[r].valueColor = COL_FG;
    } else {
        strncpy(rows[r].value, "<Enter SSID>", sizeof(rows[r].value));
        rows[r].valueColor = COL_WARN;
    }
    r++;

    strncpy(rows[r].label, "Auth", sizeof(rows[r].label));
    strncpy(rows[r].value, wifiAuthShort(sl.authType, sl.password[0] != '\0'), sizeof(rows[r].value));
    rows[r].valueColor = isEnt ? COL_WARN : COL_ACCENT;
    r++;

    if (isEnt) {
        strncpy(rows[r].label, "Username", sizeof(rows[r].label));
        if (sl.username[0]) {
            truncateStr(sl.username, rows[r].value, 18);
            rows[r].valueColor = COL_FG;
        } else {
            strncpy(rows[r].value, "<Required>", sizeof(rows[r].value));
            rows[r].valueColor = COL_ERR;
        }
        r++;
    }

    strncpy(rows[r].label, "Password", sizeof(rows[r].label));
    if (sl.password[0]) {
        snprintf(rows[r].value, sizeof(rows[r].value), "**** (%u)", static_cast<unsigned>(strlen(sl.password)));
        rows[r].valueColor = COL_OK;
    } else {
        strncpy(rows[r].value, isEnt ? "<Empty>" : "<Open>", sizeof(rows[r].value));
        rows[r].valueColor = COL_MUTED;
    }
    r++;

    strncpy(rows[r].label, "Connect Slot", sizeof(rows[r].label));
    strncpy(rows[r].value, "Go >", sizeof(rows[r].value));
    rows[r].valueColor = COL_OK;
    r++;

    strncpy(rows[r].label, "Clear Slot", sizeof(rows[r].label));
    strncpy(rows[r].value, "Del", sizeof(rows[r].value));
    rows[r].valueColor = COL_ERR;
    r++;

    drawMenuList(rows, r, selFor(Screen::WIFI_SLOT));
    drawFooter(isEnt ? "EAP: server CA cert not verified" : "Enter:Edit  ,/:Auth  Esc:Back");
}

void renderApiMenu(const AppConfig& cfg) {
    drawSubHeader("API & MODELS", "");
    MenuRow rows[7];

    strncpy(rows[0].label, "API Key/Token", sizeof(rows[0].label));
    if (cfg.apiKey[0]) {
        snprintf(rows[0].value, sizeof(rows[0].value), "Set (%uB)", static_cast<unsigned>(strlen(cfg.apiKey)));
        rows[0].valueColor = COL_OK;
    } else {
        strncpy(rows[0].value, "<Empty>", sizeof(rows[0].value));
        rows[0].valueColor = COL_ERR;
    }

    strncpy(rows[1].label, "Auth Mode", sizeof(rows[1].label));
    strncpy(rows[1].value, authModeShort(cfg.authMode), sizeof(rows[1].value));
    rows[1].valueColor = COL_ACCENT;

    strncpy(rows[2].label, "Transcribe", sizeof(rows[2].label));
    truncateStr(cfg.transcribeModel, rows[2].value, 19);
    rows[2].valueColor = COL_FG;

    strncpy(rows[3].label, "Translate", sizeof(rows[3].label));
    truncateStr(cfg.translateModel, rows[3].value, 19);
    rows[3].valueColor = COL_FG;

    strncpy(rows[4].label, "Custom Vocab", sizeof(rows[4].label));
    truncateStr(cfg.customVocab[0] ? cfg.customVocab : "<None>", rows[4].value, 18);
    rows[4].valueColor = cfg.customVocab[0] ? COL_FG : COL_MUTED;

    strncpy(rows[5].label, "WS Endpoint", sizeof(rows[5].label));
    truncateStr(cfg.wsEndpoint, rows[5].value, 17);
    rows[5].valueColor = COL_MUTED;

    strncpy(rows[6].label, "REST Endpoint", sizeof(rows[6].label));
    truncateStr(cfg.restEndpoint, rows[6].value, 17);
    rows[6].valueColor = COL_MUTED;

    drawMenuList(rows, 7, selFor(Screen::API_MENU));
    drawFooter("Enter:Edit  ,/:Cycle  Esc:Back");
}

void renderDictMenu(const AppConfig& cfg) {
    drawSubHeader("DICTATION", "");
    MenuRow rows[6];

    strncpy(rows[0].label, "Dictation Mode", sizeof(rows[0].label));
    strncpy(rows[0].value, dictationModeShort(static_cast<DictationMode>(cfg.dictationMode)), sizeof(rows[0].value));
    rows[0].valueColor = COL_ACCENT;

    strncpy(rows[1].label, "PTT Trigger", sizeof(rows[1].label));
    strncpy(rows[1].value,
            cfg.pttButton == 0 ? "G0 + Fn+Spc" : "Fn+Spc Only",
            sizeof(rows[1].value));
    rows[1].valueColor = COL_FG;

    strncpy(rows[2].label, "Typing Delay", sizeof(rows[2].label));
    snprintf(rows[2].value, sizeof(rows[2].value), "%u ms", static_cast<unsigned>(cfg.typingDelayMs));
    rows[2].valueColor = COL_FG;

    strncpy(rows[3].label, "Newline Mode", sizeof(rows[3].label));
    strncpy(rows[3].value, newlineModeShort(cfg.newlineMode), sizeof(rows[3].value));
    rows[3].valueColor = COL_ACCENT;

    strncpy(rows[4].label, "Max Record", sizeof(rows[4].label));
    snprintf(rows[4].value, sizeof(rows[4].value), "%u s", static_cast<unsigned>(cfg.maxRecordSec));
    rows[4].valueColor = COL_FG;

    strncpy(rows[5].label, "Idle API T/O", sizeof(rows[5].label));
    snprintf(rows[5].value, sizeof(rows[5].value), "%u s", static_cast<unsigned>(cfg.idleSessionTimeoutSec));
    rows[5].valueColor = COL_FG;

    drawMenuList(rows, 6, selFor(Screen::DICT_MENU));
    drawFooter(", / or Enter:Adjust  Esc:Back");
}

void renderSysMenu(const AppConfig& cfg) {
    drawSubHeader("DISPLAY & SYSTEM", "");
    MenuRow rows[4];

    strncpy(rows[0].label, "Brightness", sizeof(rows[0].label));
    snprintf(rows[0].value, sizeof(rows[0].value), "%u / 255", static_cast<unsigned>(cfg.displayBrightness));
    rows[0].valueColor = COL_ACCENT;

    strncpy(rows[1].label, "Screen Dim T/O", sizeof(rows[1].label));
    if (cfg.displayTimeoutSec == 0) {
        strncpy(rows[1].value, "Never", sizeof(rows[1].value));
    } else {
        snprintf(rows[1].value, sizeof(rows[1].value), "%u s", static_cast<unsigned>(cfg.displayTimeoutSec));
    }
    rows[1].valueColor = COL_FG;

    strncpy(rows[2].label, "Serial Log Tx", sizeof(rows[2].label));
    strncpy(rows[2].value, cfg.logTranscripts ? "ON (Debug)" : "OFF", sizeof(rows[2].value));
    rows[2].valueColor = cfg.logTranscripts ? COL_WARN : COL_OK;

    strncpy(rows[3].label, "Reboot Device", sizeof(rows[3].label));
    strncpy(rows[3].value, "Restart >", sizeof(rows[3].value));
    rows[3].valueColor = COL_ERR;

    drawMenuList(rows, 4, selFor(Screen::SYS_MENU));
    drawFooter(", / or Enter:Change  Esc:Back");
}

void renderDeviceInfo(const AppConfig& cfg) {
    auto& d = M5Cardputer.Display;
    drawSubHeader("DEVICE INFO", "v" M5STT_FW_VERSION);
    d.fillRect(0, 37, 240, 82, COL_BG);
    d.setTextSize(1);
    d.setTextDatum(TL_DATUM);

    char line[48];
    d.setTextColor(COL_FG, COL_BG);
    snprintf(line, sizeof(line), "WiFi: %s",
             WifiManager::isConnected() ? WifiManager::currentSsid() : "Disconnected");
    d.drawString(line, 6, 40);

    d.setTextColor(COL_MUTED, COL_BG);
    snprintf(line, sizeof(line), "IP:   %s (%ddBm)",
             WifiManager::isConnected() ? WifiManager::localIp() : "-",
             WifiManager::rssi());
    d.drawString(line, 6, 53);

    snprintf(line, sizeof(line), "BLE:  %s (bonds:%d)",
             BleHid::isConnected() ? "Connected" : "Idle",
             BleHid::bondedDeviceCount());
    d.drawString(line, 6, 66);

    char modelShort[30];
    truncateStr(cfg.transcribeModel, modelShort, 28);
    snprintf(line, sizeof(line), "STT:  %s", modelShort);
    d.setTextColor(COL_ACCENT, COL_BG);
    d.drawString(line, 6, 79);

    snprintf(line, sizeof(line), "Heap: %uKB free | Bat: %d%%",
             static_cast<unsigned>(ESP.getFreeHeap() / 1024),
             Hardware::getBatteryPercent());
    d.setTextColor(COL_OK, COL_BG);
    d.drawString(line, 6, 92);

    snprintf(line, sizeof(line), "Auth: %s | Key: %s",
             authModeShort(cfg.authMode),
             cfg.apiKey[0] ? "Set" : "Missing");
    d.setTextColor(COL_MUTED, COL_BG);
    d.drawString(line, 6, 105);

    drawFooter("Esc or Backspace: Back");
}

void renderTextEdit() {
    auto& d = M5Cardputer.Display;
    char countTag[16];
    snprintf(countTag, sizeof(countTag), "%u/%u",
             static_cast<unsigned>(s_editLen), static_cast<unsigned>(s_editMaxLen));
    drawSubHeader(s_editTitle, countTag);

    d.fillRect(0, 37, 240, 82, COL_BG);

    // 34 visible chars * 6px = 204px (x=14..218), leaving room for '<' at x=8 and '>' at x=226
    constexpr size_t VIS_CHARS = 34;
    if (s_editCursor < s_editScroll) {
        s_editScroll = s_editCursor;
    } else if (s_editCursor >= s_editScroll + VIS_CHARS) {
        s_editScroll = s_editCursor - VIS_CHARS + 1;
    }

    d.fillRect(6, 46, 228, 24, COL_BOX_BG);
    d.drawRect(6, 46, 228, 24, COL_ACCENT);

    d.setTextSize(1);
    d.setTextDatum(TL_DATUM);
    if (s_editScroll > 0) {
        d.setTextColor(COL_WARN, COL_BOX_BG);
        d.drawString("<", 8, 54);
    }
    if (s_editScroll + VIS_CHARS < s_editLen) {
        d.setTextColor(COL_WARN, COL_BOX_BG);
        d.drawString(">", 226, 54);
    }

    const int textX = 14;
    const int textY = 54;

    if (s_editKeepExisting && s_editLen == 0) {
        d.setTextColor(COL_MUTED, COL_BOX_BG);
        d.drawString("(saved - type new or Enter=keep)", textX, textY);
    } else {
        bool maskChars = s_editSecret && !s_editReveal;
        for (size_t i = 0; i < VIS_CHARS; ++i) {
            size_t idx = s_editScroll + i;
            bool isCur = (idx == s_editCursor);
            if (idx > s_editLen) break;

            char ch = (idx < s_editLen) ? (maskChars ? '*' : s_editBuf[idx]) : ' ';
            char s[2] = {ch, '\0'};
            int cx = textX + static_cast<int>(i) * 6;
            if (isCur) {
                d.fillRect(cx, textY - 2, 6, 12, COL_ACCENT);
                d.setTextColor(COL_BG, COL_ACCENT);
                d.drawString(s, cx, textY);
            } else {
                d.setTextColor(COL_FG, COL_BOX_BG);
                d.drawString(s, cx, textY);
            }
        }
    }

    d.setTextColor(COL_MUTED, COL_BG);
    if (s_editSecret) {
        d.drawString(s_editReveal ? "Tab:Hide  ^U/Fn+C:Clear  Fn+</>:Move"
                                  : "Tab:Show  ^U/Fn+C:Clear  Fn+</>:Move",
                     8, 80);
    } else {
        d.drawString("^U/Fn+C:Clear   Fn+</>:Move cursor", 8, 80);
    }
    d.setTextColor(COL_OK, COL_BG);
    d.drawString("Enter: Save", 8, 98);
    d.setTextColor(COL_WARN, COL_BG);
    d.drawString("Fn+` (Esc): Cancel", 110, 98);

    drawFooter(s_editKeepExisting ? "Enter:Keep  ^U:Clear  Type:Replace"
                                  : "Type on keyboard  |  Enter:Save");
}

void renderConfirmDialog() {
    auto& d = M5Cardputer.Display;
    drawSubHeader(s_confirmTitle, "");
    d.fillRect(0, 37, 240, 82, COL_BG);
    d.setTextSize(1);
    d.setTextDatum(TL_DATUM);

    d.setTextColor(COL_WARN, COL_BG);
    d.drawString(s_confirmLine1, 8, 48);
    if (s_confirmLine2[0]) {
        d.setTextColor(COL_MUTED, COL_BG);
        d.drawString(s_confirmLine2, 8, 64);
    }

    d.setTextColor(COL_ERR, COL_BG);
    d.drawString("[Enter / Y] Confirm", 8, 94);
    d.setTextColor(COL_ACCENT, COL_BG);
    d.drawString("[Esc / N] Cancel", 136, 94);

    drawFooter("Confirm action or Esc to cancel");
}

LiveStatusSnapshot captureLiveSnapshot() {
    LiveStatusSnapshot snap;
    snap.wifiConn = WifiManager::isConnected();
    snap.wifiConnecting = WifiManager::isConnecting();
    snap.rssiBucket = snap.wifiConn ? (WifiManager::rssi() / 4) : 0;
    snap.bleConn = BleHid::isConnected();
    snap.blePairing = BleHid::isPairingWindowOpen();
    snap.bleBonds = BleHid::bondedDeviceCount();
    snap.heapKb = ESP.getFreeHeap() / 1024;
    snap.batPct = Hardware::getBatteryPercent();
    strncpy(snap.ip, WifiManager::localIp(), sizeof(snap.ip) - 1);
    snap.ip[sizeof(snap.ip) - 1] = '\0';
    strncpy(snap.ssid, WifiManager::currentSsid(), sizeof(snap.ssid) - 1);
    snap.ssid[sizeof(snap.ssid) - 1] = '\0';
    return snap;
}

bool liveSnapshotChangedForScreen(Screen sc, const LiveStatusSnapshot& a, const LiveStatusSnapshot& b) {
    if (sc == Screen::ROOT) {
        return a.wifiConn != b.wifiConn || a.wifiConnecting != b.wifiConnecting ||
               a.blePairing != b.blePairing || a.bleBonds != b.bleBonds ||
               strcmp(a.ssid, b.ssid) != 0;
    }
    if (sc == Screen::WIFI_MENU) {
        return a.wifiConn != b.wifiConn || a.wifiConnecting != b.wifiConnecting ||
               a.rssiBucket != b.rssiBucket ||
               strcmp(a.ip, b.ip) != 0 || strcmp(a.ssid, b.ssid) != 0;
    }
    if (sc == Screen::DEVICE_INFO) {
        return a.wifiConn != b.wifiConn || a.rssiBucket != b.rssiBucket ||
               a.bleConn != b.bleConn || a.bleBonds != b.bleBonds ||
               a.heapKb != b.heapKb || a.batPct != b.batPct ||
               strcmp(a.ip, b.ip) != 0 || strcmp(a.ssid, b.ssid) != 0;
    }
    return false;
}

}  // namespace

void enter(AppConfig& cfg) {
    (void)cfg;
    s_active = true;
    s_dirty = true;
    s_closeRequested = false;
    s_apiConfigChanged = false;
    s_configDirty = false;
    s_toast[0] = '\0';
    s_screen = Screen::ROOT;
    clearEditScratch();
    memset(s_scanPendingUser, 0, sizeof(s_scanPendingUser));
    s_liveSnap = captureLiveSnapshot();
    s_lastStatusPollMs = millis();
}

void exit(AppConfig& cfg) {
    flushDeferredSave(cfg);
    WifiManager::cancelScan();
    s_active = false;
    s_closeRequested = false;
    clearEditScratch();
    memset(s_scanPendingUser, 0, sizeof(s_scanPendingUser));
    s_toast[0] = '\0';
}

bool isActive() {
    return s_active;
}

void handleKey(AppConfig& cfg, const UiKeyEvent& key) {
    if (!s_active || key.type == UiKeyType::NONE) return;

    switch (s_screen) {
        case Screen::ROOT:           handleRootKey(cfg, key); break;
        case Screen::WIFI_MENU:      handleWifiMenuKey(cfg, key); break;
        case Screen::WIFI_SCAN:      handleWifiScanKey(cfg, key); break;
        case Screen::WIFI_PICK_SLOT: handleWifiPickSlotKey(cfg, key); break;
        case Screen::WIFI_SLOT:      handleWifiSlotKey(cfg, key); break;
        case Screen::API_MENU:       handleApiMenuKey(cfg, key); break;
        case Screen::DICT_MENU:      handleDictMenuKey(cfg, key); break;
        case Screen::SYS_MENU:       handleSysMenuKey(cfg, key); break;
        case Screen::DEVICE_INFO:
            if (isMenuBack(key) || (!key.isRepeat && isMenuLeft(key)) || isMenuSelect(key)) {
                goToScreen(cfg, Screen::ROOT);
            }
            break;
        case Screen::TEXT_EDIT:      handleTextEditKey(cfg, key); break;
        case Screen::CONFIRM_DIALOG: handleConfirmKey(cfg, key); break;
        default: break;
    }
}

void update(AppConfig& cfg) {
    (void)cfg;
    if (!s_active) return;

    uint32_t now = millis();

    if (s_toast[0] != '\0' && static_cast<int32_t>(now - s_toastUntilMs) >= 0) {
        s_toast[0] = '\0';
        s_dirty = true;
    }

    if (WifiManager::consumeScanCompleteFlag()) {
        s_dirty = true;
    }

    // Change-driven refresh (zero periodic flicker when status hasn't changed)
    if (now - s_lastStatusPollMs >= 400UL) {
        s_lastStatusPollMs = now;
        LiveStatusSnapshot cur = captureLiveSnapshot();
        if (liveSnapshotChangedForScreen(s_screen, s_liveSnap, cur)) {
            s_liveSnap = cur;
            s_dirty = true;
        }
    }
}

bool isDirty() {
    return s_dirty;
}

void render(const AppConfig& cfg, bool forceFullBody) {
    if (!s_active) return;
    if (!forceFullBody && !s_dirty) return;
    s_dirty = false;
    s_liveSnap = captureLiveSnapshot();

    switch (s_screen) {
        case Screen::ROOT:           renderRoot(cfg); break;
        case Screen::WIFI_MENU:      renderWifiMenu(cfg); break;
        case Screen::WIFI_SCAN:      renderWifiScan(); break;
        case Screen::WIFI_PICK_SLOT: renderWifiPickSlot(cfg); break;
        case Screen::WIFI_SLOT:      renderWifiSlot(cfg); break;
        case Screen::API_MENU:       renderApiMenu(cfg); break;
        case Screen::DICT_MENU:      renderDictMenu(cfg); break;
        case Screen::SYS_MENU:       renderSysMenu(cfg); break;
        case Screen::DEVICE_INFO:    renderDeviceInfo(cfg); break;
        case Screen::TEXT_EDIT:      renderTextEdit(); break;
        case Screen::CONFIRM_DIALOG: renderConfirmDialog(); break;
        default: break;
    }
}

bool consumeCloseRequested() {
    if (!s_closeRequested) return false;
    s_closeRequested = false;
    return true;
}

bool hasApiConfigChanged() {
    return s_apiConfigChanged;
}

void clearApiConfigChanged() {
    s_apiConfigChanged = false;
}

}  // namespace SettingsUI

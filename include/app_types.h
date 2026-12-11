#pragma once

#include <stdint.h>
#include <stddef.h>

enum class AppState : uint8_t {
    IDLE = 0,
    RECORDING,
    FINALIZING,
    TRANSLATING,
    TYPING,
    COMPLETED,
    CANCELLED,
    ERROR,
    SETTINGS,
    RETRY_CONFIRM,
    BLE_PENDING_CONFIRM
};

enum class DictationMode : uint8_t {
    ENGLISH_SMART = 0,
    MANDARIN_TO_ENGLISH = 1
};

enum class AuthMode : uint8_t {
    API_KEY_QUERY = 0,    // ?key=<apiKey> (Google AI Studio / Developer API)
    API_KEY_HEADER = 1,   // x-goog-api-key: <apiKey>
    BEARER_TOKEN = 2,     // Authorization: Bearer <token> (Google Cloud OAuth)
    EPHEMERAL_TOKEN = 3   // Authorization: Token <token> (Gemini Ephemeral Token)
};

enum class PttButtonMode : uint8_t {
    BTN_G0_AND_KB = 0,    // Both G0 and Fn+Space (default)
    KEY_FN_SPACE_ONLY = 1
};

enum class NewlineMode : uint8_t {
    SPACE = 0,        // Replace newlines with space (safe default: never auto-submits)
    SHIFT_ENTER = 1,  // Send Shift+Enter for soft line break
    ENTER = 2         // Send literal Enter
};

enum class ApiConnState : uint8_t {
    DISCONNECTED = 0,
    CONNECTING,
    READY,
    STREAMING,
    ERROR_AUTH,
    ERROR_RATE_LIMIT,
    ERROR_NET
};

enum class WifiAuthType : uint8_t {
    PSK = 0,       // Open (empty password) or WPA/WPA2/WPA3-PSK (password only)
    EAP_PEAP = 1,  // WPA2-Enterprise PEAP (username + password)
    EAP_TTLS = 2   // WPA2-Enterprise TTLS (username + password)
};

struct WifiCredSlot {
    char ssid[33];
    char username[65];  // WPA2-Enterprise username/identity (unused for PSK/Open)
    char password[65];  // PSK passphrase or EAP password
    uint8_t authType;   // WifiAuthType (0..2)
};

static constexpr size_t MAX_WIFI_SLOTS = 3;

struct AppConfig {
    WifiCredSlot wifi[MAX_WIFI_SLOTS];
    char apiKey[512];               // Large enough for OAuth / Ephemeral tokens
    uint8_t authMode;               // AuthMode (0..3)
    char wsEndpoint[256];           // Full wss:// URL (without ?key=...)
    char restEndpoint[192];         // Base https://.../v1beta/models
    char transcribeModel[64];       // e.g. gemini-transcribe-live-1
    char translateModel[64];        // e.g. gemini-3.5-flash-lite
    char customVocab[256];          // Comma-separated biasing terms
    uint8_t dictationMode;          // DictationMode (0..1)
    uint16_t typingDelayMs;         // Delay per keystroke (ms)
    uint8_t pttButton;              // PttButtonMode (0..1)
    uint8_t newlineMode;            // NewlineMode (0..2)
    uint16_t displayTimeoutSec;     // 0 = never dim
    uint16_t maxRecordSec;          // Max single recording duration (sec)
    uint16_t idleSessionTimeoutSec; // Close idle WS session after N sec
    uint8_t logTranscripts;         // 0 = disabled (default), 1 = enabled
    uint8_t displayBrightness;      // 20..255
};

struct TelemetryMetrics {
    uint32_t freeHeap = 0;
    uint32_t minFreeHeap = 0;
    uint32_t largestFreeBlock = 0;
    uint32_t loopStackHighWater = 0;
    uint32_t audioOverruns = 0;
    uint32_t wsConnectMs = 0;
    uint32_t recordStartLatencyMs = 0;
    uint32_t finalizeLatencyMs = 0;
    uint32_t translateLatencyMs = 0;
    uint32_t typeLatencyMs = 0;
    float lastRms = 0.0f;
    int16_t lastPeak = 0;
    uint32_t clippingSamples = 0;
    uint32_t totalCycles = 0;
    uint32_t failedCycles = 0;
};

inline const char* appStateName(AppState s) {
    switch (s) {
        case AppState::IDLE: return "IDLE";
        case AppState::RECORDING: return "RECORDING";
        case AppState::FINALIZING: return "FINALIZING";
        case AppState::TRANSLATING: return "TRANSLATING";
        case AppState::TYPING: return "TYPING";
        case AppState::COMPLETED: return "COMPLETED";
        case AppState::CANCELLED: return "CANCELLED";
        case AppState::ERROR: return "ERROR";
        case AppState::SETTINGS: return "SETTINGS";
        case AppState::RETRY_CONFIRM: return "RETRY?";
        case AppState::BLE_PENDING_CONFIRM: return "SEND?";
        default: return "?";
    }
}

inline const char* dictationModeShort(DictationMode m) {
    return (m == DictationMode::MANDARIN_TO_ENGLISH) ? "ZH->EN" : "EN-SMART";
}

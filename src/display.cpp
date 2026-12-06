#include "display.h"

#include <Arduino.h>
#include <M5Cardputer.h>
#include <string>
#include <string.h>

namespace DisplayUI {

namespace {

// Minimal high-contrast 240x135 horizontal landscape palette
constexpr uint16_t COL_BG      = 0x0841;  // Dark charcoal
constexpr uint16_t COL_BAR     = 0x18E3;  // Top status bar
constexpr uint16_t COL_FG      = TFT_WHITE;
constexpr uint16_t COL_MUTED   = 0x9CF3;  // Light gray
constexpr uint16_t COL_OK      = 0x07E0;  // Green
constexpr uint16_t COL_WARN    = 0xFD20;  // Orange
constexpr uint16_t COL_ERR     = 0xF800;  // Red
constexpr uint16_t COL_ACCENT  = 0x05FF;  // Cyan
constexpr uint16_t COL_REC     = 0xE800;  // Recording red

// Cached previous render values for flicker-free dirty tracking
struct CachedState {
    bool initialized = false;
    AppState state = static_cast<AppState>(255);
    DictationMode mode = DictationMode::ENGLISH_SMART;
    bool bleConnected = false;
    bool blePairingWindow = false;
    bool wifiConnected = false;
    bool apModeActive = false;
    ApiConnState apiState = ApiConnState::DISCONNECTED;
    int batteryPercent = -1;
    uint32_t freeHeapKb = 0;
    uint16_t typingDelayMs = 0;
    uint32_t lastTenths = 0xFFFFFFFF;
    int lastBarW = -1;
    uint16_t lastBarCol = 0;
    std::string statusLine;
    std::string interimText;
    std::string finalPreview;
};

CachedState s_prev;
uint32_t s_lastTickMs = 0;

const char* safeStr(const char* s) {
    return s ? s : "";
}

const char* apiShortLabel(ApiConnState st) {
    switch (st) {
        case ApiConnState::READY: return "API:RDY";
        case ApiConnState::STREAMING: return "API:STR";
        case ApiConnState::CONNECTING: return "API:...";
        case ApiConnState::ERROR_AUTH: return "API:KEY";
        case ApiConnState::ERROR_RATE_LIMIT: return "API:429";
        case ApiConnState::ERROR_NET: return "API:ERR";
        default: return "API:OFF";
    }
}

uint16_t apiColor(ApiConnState st) {
    switch (st) {
        case ApiConnState::READY:
        case ApiConnState::STREAMING:
            return COL_OK;
        case ApiConnState::CONNECTING:
            return COL_WARN;
        case ApiConnState::ERROR_AUTH:
        case ApiConnState::ERROR_RATE_LIMIT:
        case ApiConnState::ERROR_NET:
            return COL_ERR;
        default:
            return COL_MUTED;
    }
}

void drawTopBar(const DisplayModel& m) {
    auto& d = M5Cardputer.Display;
    d.fillRect(0, 0, 240, 20, COL_BAR);
    d.setTextSize(1);
    d.setTextDatum(TL_DATUM);

    d.setTextColor(m.bleConnected ? COL_ACCENT : (m.blePairingWindow ? COL_WARN : COL_MUTED), COL_BAR);
    d.drawString(m.bleConnected ? "BLE:OK" : (m.blePairingWindow ? "BLE:PR" : "BLE:--"), 4, 6);

    d.setTextColor(m.wifiConnected ? COL_OK : (m.apModeActive ? COL_WARN : COL_MUTED), COL_BAR);
    d.drawString(m.apModeActive ? "AP:ON" : (m.wifiConnected ? "WiFi:OK" : "WiFi:--"), 52, 6);

    d.setTextColor(apiColor(m.apiState), COL_BAR);
    d.drawString(apiShortLabel(m.apiState), 106, 6);

    char batBuf[16];
    snprintf(batBuf, sizeof(batBuf), "%3d%%", m.batteryPercent);
    uint16_t batCol = (m.batteryPercent <= 15) ? COL_ERR : (m.batteryPercent <= 35 ? COL_WARN : COL_OK);
    d.setTextColor(batCol, COL_BAR);
    d.setTextDatum(TR_DATUM);
    d.drawString(batBuf, 236, 6);
    d.setTextDatum(TL_DATUM);
}

void drawWrappedText(int x, int y, int maxCharsPerLine, int maxLines, const char* text, uint16_t color, uint16_t bg) {
    auto& d = M5Cardputer.Display;
    d.setTextSize(1);
    d.setTextDatum(TL_DATUM);
    d.setTextColor(color, bg);
    if (!text || !text[0]) return;

    size_t len = strlen(text);
    size_t capacity = static_cast<size_t>(maxCharsPerLine * maxLines);
    size_t offset = (len > capacity) ? (len - capacity) : 0;

    char lineBuf[44];
    for (int line = 0; line < maxLines && offset < len; ++line) {
        size_t n = 0;
        while (offset < len && n < static_cast<size_t>(maxCharsPerLine) && n < sizeof(lineBuf) - 1) {
            char c = text[offset++];
            if (c == '\n') break;
            lineBuf[n++] = (c >= 0x20 && c <= 0x7E) ? c : ' ';
        }
        lineBuf[n] = '\0';
        d.drawString(lineBuf, x, y + line * 12);
    }
}

void drawIdleFooter(const DisplayModel& m) {
    auto& d = M5Cardputer.Display;
    d.fillRect(0, 112, 240, 23, COL_BG);
    d.setTextSize(1);
    d.setTextDatum(TL_DATUM);
    if (m.statusLine && m.statusLine[0]) {
        d.setTextColor(COL_WARN, COL_BG);
        d.drawString(m.statusLine, 8, 114);
    } else {
        char heapBuf[44];
        snprintf(heapBuf, sizeof(heapBuf), "Ready | Heap:%uKB | Speed:%ums",
                 static_cast<unsigned>(m.freeHeapKb),
                 static_cast<unsigned>(m.typingDelayMs));
        d.setTextColor(COL_MUTED, COL_BG);
        d.drawString(heapBuf, 8, 114);
    }
}

void drawRecordingDynamic(const DisplayModel& m, bool fullBody) {
    auto& d = M5Cardputer.Display;

    // 1. Timer updated in-place only when 0.1s ticks
    uint32_t tenthsTotal = m.elapsedMs / 100;
    if (fullBody || tenthsTotal != s_prev.lastTenths) {
        s_prev.lastTenths = tenthsTotal;
        char dur[16];
        uint32_t sec = tenthsTotal / 10;
        uint32_t tenths = tenthsTotal % 10;
        snprintf(dur, sizeof(dur), "%02u.%us ", static_cast<unsigned>(sec), static_cast<unsigned>(tenths));
        d.setTextSize(2);
        d.setTextColor(COL_FG, COL_BG);
        d.setTextDatum(TR_DATUM);
        d.drawString(dur, 236, 26);
        d.setTextDatum(TL_DATUM);
    }

    // 2. Mic level meter updated cleanly without wiping border or rest of screen
    int barW = static_cast<int>(m.micLevel * 220.0f);
    if (barW > 220) barW = 220;
    if (barW < 0) barW = 0;
    uint16_t barCol = m.micClipping ? COL_ERR : (m.micLevel > 0.75f ? COL_WARN : COL_OK);
    if (fullBody || barW != s_prev.lastBarW || barCol != s_prev.lastBarCol) {
        if (barW > 0) {
            d.fillRect(10, 52, barW, 10, barCol);
        }
        if (barW < 220) {
            d.fillRect(10 + barW, 52, 220 - barW, 10, COL_BG);
        }
        s_prev.lastBarW = barW;
        s_prev.lastBarCol = barCol;
    }

    // 3. Interim text updated only when text actually changes
    const char* interim = safeStr(m.interimText);
    if (fullBody || s_prev.interimText != interim) {
        s_prev.interimText = interim;
        d.fillRect(0, 68, 240, 67, COL_BG);
        if (interim[0] != '\0') {
            drawWrappedText(8, 70, 37, 5, interim, COL_FG, COL_BG);
        } else {
            d.setTextSize(1);
            d.setTextColor(COL_MUTED, COL_BG);
            d.drawString("Listening... Release key to send", 8, 74);
            d.drawString("Press Fn+` (Esc) to cancel", 8, 92);
        }
    }
}

void drawProcessingDynamic(const DisplayModel& m, bool fullBody) {
    auto& d = M5Cardputer.Display;
    uint32_t tenthsTotal = m.elapsedMs / 100;
    if (fullBody || tenthsTotal != s_prev.lastTenths) {
        s_prev.lastTenths = tenthsTotal;
        char el[32];
        snprintf(el, sizeof(el), "Elapsed: %u.%us   ",
                 static_cast<unsigned>(tenthsTotal / 10),
                 static_cast<unsigned>(tenthsTotal % 10));
        d.setTextSize(1);
        d.setTextDatum(TL_DATUM);
        d.setTextColor(COL_FG, COL_BG);
        d.drawString(el, 8, 58);
    }

    const char* interim = safeStr(m.interimText);
    if (fullBody || s_prev.interimText != interim) {
        s_prev.interimText = interim;
        d.fillRect(0, 74, 240, 40, COL_BG);
        if (interim[0] != '\0') {
            drawWrappedText(8, 76, 37, 3, interim, COL_MUTED, COL_BG);
        }
    }
}

}  // namespace

void init() {
    auto& d = M5Cardputer.Display;
    d.setRotation(0);
    if (d.width() < d.height()) {
        d.setRotation(1);
    }
    d.fillScreen(COL_BG);
    d.setTextWrap(false);
    s_prev = CachedState{};
}

void render(const DisplayModel& m, bool forceFullRedraw) {
    uint32_t now = millis();
    bool stateChanged = (!s_prev.initialized || m.state != s_prev.state);

    // Rate-limit periodic non-forced refreshes to ~12 Hz (80ms)
    if (!forceFullRedraw && !stateChanged && (now - s_lastTickMs < 80)) {
        return;
    }
    s_lastTickMs = now;

    bool topBarDirty = forceFullRedraw || !s_prev.initialized ||
                       m.bleConnected != s_prev.bleConnected ||
                       m.blePairingWindow != s_prev.blePairingWindow ||
                       m.wifiConnected != s_prev.wifiConnected ||
                       m.apModeActive != s_prev.apModeActive ||
                       m.apiState != s_prev.apiState ||
                       m.batteryPercent != s_prev.batteryPercent;

    const char* statusStr = safeStr(m.statusLine);
    const char* previewStr = safeStr(m.finalPreview);

    bool needFullBody = forceFullRedraw || stateChanged;

    // For static states, check whether body content actually changed
    bool idleFooterDirty = false;
    if (!needFullBody) {
        if (m.state == AppState::IDLE) {
            if (m.mode != s_prev.mode) {
                needFullBody = true;
            } else if (s_prev.statusLine != statusStr ||
                       m.freeHeapKb != s_prev.freeHeapKb ||
                       m.typingDelayMs != s_prev.typingDelayMs) {
                idleFooterDirty = true;
            }
        } else if (m.state == AppState::TYPING || m.state == AppState::COMPLETED ||
                   m.state == AppState::ERROR || m.state == AppState::RETRY_CONFIRM ||
                   m.state == AppState::BLE_PENDING_CONFIRM) {
            if (s_prev.finalPreview != previewStr || s_prev.statusLine != statusStr) {
                needFullBody = true;
            }
        }
    }

    // Dynamic states update only their live regions in-place
    bool isDynamicState = (m.state == AppState::RECORDING ||
                           m.state == AppState::FINALIZING ||
                           m.state == AppState::TRANSLATING);

    if (!topBarDirty && !needFullBody && !idleFooterDirty && !isDynamicState) {
        return;  // Nothing changed -> zero SPI writes, zero flicker!
    }

    auto& d = M5Cardputer.Display;
    d.startWrite();

    if (topBarDirty) {
        drawTopBar(m);
        s_prev.bleConnected = m.bleConnected;
        s_prev.blePairingWindow = m.blePairingWindow;
        s_prev.wifiConnected = m.wifiConnected;
        s_prev.apModeActive = m.apModeActive;
        s_prev.apiState = m.apiState;
        s_prev.batteryPercent = m.batteryPercent;
    }

    if (needFullBody) {
        d.fillRect(0, 20, 240, 115, COL_BG);
        s_prev.state = m.state;
        s_prev.mode = m.mode;
        s_prev.statusLine = statusStr;
        s_prev.finalPreview = previewStr;
        s_prev.freeHeapKb = m.freeHeapKb;
        s_prev.typingDelayMs = m.typingDelayMs;
        s_prev.lastTenths = 0xFFFFFFFF;
        s_prev.lastBarW = -1;
        s_prev.lastBarCol = 0;

        switch (m.state) {
            case AppState::IDLE:
                d.setTextSize(2);
                d.setTextDatum(TL_DATUM);
                d.setTextColor(COL_FG, COL_BG);
                d.drawString(dictationModeShort(m.mode), 8, 28);

                d.setTextSize(1);
                d.setTextColor(COL_ACCENT, COL_BG);
                d.drawString("Hold [Fn+Space] or [G0] to talk", 8, 54);

                d.setTextColor(COL_MUTED, COL_BG);
                d.drawString("Fn+D:EN  Fn+T:ZH->EN  Fn+S:Setup", 8, 74);
                d.drawString("Fn+R:Retry  Fn+P:Pair  Esc:Cancel", 8, 90);
                drawIdleFooter(m);
                break;

            case AppState::RECORDING:
                d.fillCircle(14, 34, 6, COL_REC);
                d.setTextSize(2);
                d.setTextDatum(TL_DATUM);
                d.setTextColor(COL_REC, COL_BG);
                d.drawString("REC", 26, 26);
                d.drawRect(8, 50, 224, 14, COL_MUTED);
                drawRecordingDynamic(m, true);
                break;

            case AppState::FINALIZING:
            case AppState::TRANSLATING:
                d.setTextSize(2);
                d.setTextDatum(TL_DATUM);
                d.setTextColor(COL_ACCENT, COL_BG);
                d.drawString(m.state == AppState::TRANSLATING ? "TRANSLATING" : "FINALIZING", 8, 30);
                d.setTextSize(1);
                d.setTextColor(COL_MUTED, COL_BG);
                d.drawString("Fn+` (Esc) to cancel", 8, 118);
                drawProcessingDynamic(m, true);
                break;

            case AppState::TYPING:
                d.setTextSize(2);
                d.setTextDatum(TL_DATUM);
                d.setTextColor(COL_OK, COL_BG);
                d.drawString("TYPING...", 8, 28);
                drawWrappedText(8, 56, 37, 5, previewStr, COL_FG, COL_BG);
                break;

            case AppState::COMPLETED:
                d.setTextSize(1);
                d.setTextDatum(TL_DATUM);
                d.setTextColor(COL_OK, COL_BG);
                d.drawString("DONE - Inserted via BLE HID", 8, 26);
                drawWrappedText(8, 42, 37, 6, previewStr, COL_FG, COL_BG);
                if (statusStr[0]) {
                    d.setTextColor(COL_MUTED, COL_BG);
                    d.drawString(statusStr, 8, 120);
                }
                break;

            case AppState::CANCELLED:
                d.setTextSize(2);
                d.setTextDatum(TL_DATUM);
                d.setTextColor(COL_WARN, COL_BG);
                d.drawString("CANCELLED", 8, 40);
                d.setTextSize(1);
                d.setTextColor(COL_MUTED, COL_BG);
                d.drawString(statusStr[0] ? statusStr : "Cancelled. Returning...", 8, 72);
                break;

            case AppState::ERROR:
                d.setTextSize(2);
                d.setTextDatum(TL_DATUM);
                d.setTextColor(COL_ERR, COL_BG);
                d.drawString("ERROR", 8, 26);
                drawWrappedText(8, 52, 37, 4, statusStr, COL_FG, COL_BG);
                d.setTextColor(COL_MUTED, COL_BG);
                d.drawString("Press Esc, Fn+S, or wait...", 8, 118);
                break;

            case AppState::SETTINGS: {
                d.setTextSize(2);
                d.setTextDatum(TL_DATUM);
                d.setTextColor(COL_WARN, COL_BG);
                d.drawString("SETUP PORTAL", 8, 24);
                d.setTextSize(1);
                d.setTextColor(COL_FG, COL_BG);
                char line1[48], line2[48], line3[48];
                snprintf(line1, sizeof(line1), "SSID: %s", safeStr(m.apSsid));
                snprintf(line2, sizeof(line2), "Pass: %s", safeStr(m.apPassword));
                snprintf(line3, sizeof(line3), "URL:  http://%s", m.apIp && m.apIp[0] ? m.apIp : "192.168.4.1");
                d.drawString(line1, 8, 50);
                d.setTextColor(COL_ACCENT, COL_BG);
                d.drawString(line2, 8, 66);
                d.setTextColor(COL_FG, COL_BG);
                d.drawString(line3, 8, 82);
                d.setTextColor(COL_MUTED, COL_BG);
                d.drawString("Press Esc or Fn+S to close", 8, 114);
                break;
            }

            case AppState::RETRY_CONFIRM:
            case AppState::BLE_PENDING_CONFIRM:
                d.setTextSize(1);
                d.setTextDatum(TL_DATUM);
                d.setTextColor(COL_WARN, COL_BG);
                d.drawString(m.state == AppState::RETRY_CONFIRM
                                 ? "RETRY LAST TRANSCRIPT?"
                                 : "BLE RECONNECTED - TYPE HELD TEXT?",
                             8, 26);
                drawWrappedText(8, 42, 37, 5, previewStr, COL_FG, COL_BG);
                d.setTextColor(COL_ACCENT, COL_BG);
                d.drawString("[Enter] Type now    [Esc] Cancel", 8, 116);
                break;
        }
    } else if (idleFooterDirty) {
        s_prev.statusLine = statusStr;
        s_prev.freeHeapKb = m.freeHeapKb;
        s_prev.typingDelayMs = m.typingDelayMs;
        drawIdleFooter(m);
    } else if (m.state == AppState::RECORDING) {
        drawRecordingDynamic(m, false);
    } else if (m.state == AppState::FINALIZING || m.state == AppState::TRANSLATING) {
        drawProcessingDynamic(m, false);
    }

    s_prev.initialized = true;
    d.endWrite();
}

}  // namespace DisplayUI

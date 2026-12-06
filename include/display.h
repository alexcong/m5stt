#pragma once

#include <stdint.h>
#include "app_types.h"

struct DisplayModel {
    AppState state = AppState::IDLE;
    DictationMode mode = DictationMode::ENGLISH_SMART;
    bool bleConnected = false;
    bool wifiConnected = false;
    bool apModeActive = false;
    ApiConnState apiState = ApiConnState::DISCONNECTED;
    int batteryPercent = 0;
    uint32_t elapsedMs = 0;
    float micLevel = 0.0f;       // 0.0 .. 1.0
    bool micClipping = false;
    const char* interimText = "";
    const char* finalPreview = "";
    const char* statusLine = "";
    const char* apSsid = "";
    const char* apPassword = "";
    const char* apIp = "";
    bool blePairingWindow = false;
    uint32_t freeHeapKb = 0;
    uint16_t typingDelayMs = 12;
};

namespace DisplayUI {

void init();
void render(const DisplayModel& model, bool forceFullRedraw = false);

}  // namespace DisplayUI

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string>
#include "app_types.h"

namespace BleHid {

struct KeyReport {
    uint8_t modifiers;
    uint8_t reserved;
    uint8_t keys[6];
};

bool init(const char* deviceName = "Cardputer ADV AI");
void update();
bool isConnected();

// Monotonic counter incremented on every BLE connect & disconnect (fixes H4)
uint32_t connectionGeneration();

// Explicit pairing window for new hosts once >=1 device is bonded (fixes M1)
void openPairingWindow(uint32_t durationMs = 60000UL);
bool isPairingWindowOpen();
int bondedDeviceCount();

bool consumeConnectedEvent();
bool consumeDisconnectedEvent();

void sendReport(const KeyReport& report);
void releaseAll();

// Type normalized US ANSI ASCII string into paired host.
// Handles NewlineMode (Space / Shift+Enter / Enter), host Caps Lock LED state,
// checked notify() retries, and reports exact next string index on partial stop (fixes H2, H4, H8).
bool typeAsciiString(const std::string& text,
                     uint16_t keyDelayMs,
                     NewlineMode nlMode,
                     bool (*cancelCheck)(),
                     size_t* outNextIndex = nullptr,
                     size_t* outCharsTyped = nullptr);

void setBatteryLevel(uint8_t percent);

}  // namespace BleHid

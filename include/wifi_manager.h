#pragma once

#include <stddef.h>
#include <stdint.h>
#include "app_types.h"

struct WifiScanEntry {
    char ssid[33];
    int8_t rssi;
    bool isOpen;
    bool isEnterprise;
};

namespace WifiManager {

static constexpr size_t MAX_SCAN_RESULTS = 16;

void init(AppConfig& cfg);
void update(AppConfig& cfg);

bool isConnected();
bool isConnecting();
const char* currentSsid();
const char* localIp();
int rssi();

// True once when Wi-Fi drops from connected state (allows main.cpp to free TLS RAM before EAP retry)
bool consumeDisconnectedEvent();

// Disconnect STA immediately (clears AP config and Enterprise state)
void disconnect();

// Disconnect and trigger immediate reconnect attempt if any usable slot exists
void requestReconnect();

// Connect specifically to the given Wi-Fi slot index (0..MAX_WIFI_SLOTS-1)
bool connectSlot(size_t slotIndex);

// Non-blocking Wi-Fi network scan for the built-in display Settings UI
bool startScan();
void cancelScan();
bool isScanning();
bool scanFailed();
bool consumeScanCompleteFlag();
size_t scanResultCount();
const WifiScanEntry* scanResults();

}  // namespace WifiManager

#pragma once

#include <stdint.h>
#include "app_types.h"

namespace WifiManager {

void init(AppConfig& cfg);
void update(AppConfig& cfg);

bool isConnected();
const char* currentSsid();
const char* localIp();
int rssi();

// Trigger immediate reconnect attempt (e.g. after config update)
void requestReconnect();

// Temporary WPA2 local configuration portal (explicitly enabled via Fn+S)
bool startConfigPortal(AppConfig& cfg);
void stopConfigPortal();
bool isPortalActive();
bool consumeConfigChangedFlag();
const char* portalSsid();
const char* portalPassword();
const char* portalIp();

}  // namespace WifiManager

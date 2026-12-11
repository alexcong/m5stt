#pragma once

#include "app_types.h"

namespace ConfigManager {

void loadDefaults(AppConfig& cfg);
void sanitize(AppConfig& cfg);
bool load(AppConfig& cfg);
bool save(AppConfig& cfg);
bool resetDefaults(AppConfig& cfg);

// Validate that an endpoint URL uses wss:// (or https://) and targets a Google API host
// (generativelanguage.googleapis.com or *.googleapis.com) to prevent endpoint-hijacking.
bool isAllowedGoogleEndpoint(const char* url, bool requireWss);

// Validate Gemini model identifier ([A-Za-z0-9._/-], non-empty, no "..").
bool isValidModelName(const char* model);

// Validate Wi-Fi personal passphrase: empty (Open), 8..63 printable ASCII, or 64 hex chars.
bool isValidWifiPsk(const char* passphrase);

// Convenience helpers
bool hasAnyWifi(const AppConfig& cfg);
bool hasUsableWifiSlot(const WifiCredSlot& slot);
bool hasApiKey(const AppConfig& cfg);

// Safe logging: never prints API keys or Wi-Fi passwords
void printSanitized(const AppConfig& cfg);

}  // namespace ConfigManager

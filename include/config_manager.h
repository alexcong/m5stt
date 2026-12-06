#pragma once

#include "app_types.h"

namespace ConfigManager {

void loadDefaults(AppConfig& cfg);
bool load(AppConfig& cfg);
bool save(const AppConfig& cfg);
bool resetDefaults(AppConfig& cfg);

// Validate that an endpoint URL uses wss:// (or https://) and targets a Google API host
// (generativelanguage.googleapis.com or *.googleapis.com) to prevent endpoint-hijacking.
bool isAllowedGoogleEndpoint(const char* url, bool requireWss);

// Convenience helpers
bool hasAnyWifi(const AppConfig& cfg);
bool hasApiKey(const AppConfig& cfg);

// Safe logging: never prints API keys or Wi-Fi passwords
void printSanitized(const AppConfig& cfg);

}  // namespace ConfigManager

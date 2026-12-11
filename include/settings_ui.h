#pragma once

#include <stdint.h>
#include "app_types.h"
#include "keyboard.h"

namespace SettingsUI {

void enter(AppConfig& cfg);
void exit(AppConfig& cfg);
bool isActive();

// Handle a debounced/repeated UI key event from KeyboardInput.
void handleKey(AppConfig& cfg, const UiKeyEvent& key);

// Periodic update (handles async Wi-Fi scan completion, status change detection, toast expiry).
void update(AppConfig& cfg);

// Returns true if the settings body needs redraw on the LCD.
bool isDirty();

// Draw the Settings UI body (y = 20..134) inside an active Display startWrite()/endWrite() block.
void render(const AppConfig& cfg, bool forceFullBody);

// Signals consumed by main.cpp
bool consumeCloseRequested();
bool hasApiConfigChanged();
void clearApiConfigChanged();

}  // namespace SettingsUI

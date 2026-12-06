#pragma once

#include <stdint.h>
#include "app_types.h"
#include "ble_hid.h"

enum class ControlAction : uint8_t {
    NONE = 0,
    MODE_ENGLISH,      // Fn + D
    MODE_MANDARIN,     // Fn + T
    TOGGLE_SETTINGS,   // Fn + S
    RETRY_LAST,        // Fn + R
    OPEN_PAIRING,      // Fn + P
    CANCEL,            // Esc (Fn + `)
    CONFIRM            // Enter (when in confirmation prompt)
};

struct KeyboardEvents {
    bool anyActivity = false;
    bool anyKeyHeld = false;
    bool pttHeld = false;
    bool pttJustPressed = false;
    bool pttJustReleased = false;
    ControlAction action = ControlAction::NONE;
    bool hasHidReport = false;
    BleHid::KeyReport hidReport = {0, 0, {0, 0, 0, 0, 0, 0}};
};

namespace KeyboardInput {

void init();
void drainEvents();

KeyboardEvents poll(const AppConfig& cfg, AppState currentState, bool passthroughHid);

// Lightweight check for Esc during blocking operations like HID typing.
bool isCancelPressed();

}  // namespace KeyboardInput

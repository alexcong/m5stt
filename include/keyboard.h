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

enum class UiKeyType : uint8_t {
    NONE = 0,
    CHAR,       // Printable ASCII in ch (0x20..0x7E)
    UP,         // Fn + ;
    DOWN,       // Fn + .
    LEFT,       // Fn + ,
    RIGHT,      // Fn + /
    ENTER,      // Enter
    BACKSPACE,  // Backspace
    DEL,        // Fn + Backspace
    ESC,        // Fn + `
    TAB,        // Tab (shift flag set for Shift+Tab)
    CLEAR_LINE  // Ctrl+U or Fn+C
};

struct UiKeyEvent {
    UiKeyType type = UiKeyType::NONE;
    char ch = 0;
    bool shift = false;
    bool fn = false;
    bool ctrl = false;
    bool isRepeat = false;
};

struct KeyboardEvents {
    bool anyActivity = false;
    bool anyKeyHeld = false;
    bool pttHeld = false;
    bool pttJustPressed = false;
    bool pttJustReleased = false;
    ControlAction action = ControlAction::NONE;
    UiKeyEvent uiKey = {};
    bool hasHidReport = false;
    BleHid::KeyReport hidReport = {0, 0, {0, 0, 0, 0, 0, 0}};
};

namespace KeyboardInput {

void init();
void drainEvents();
void suppressUntilRelease();

KeyboardEvents poll(const AppConfig& cfg, AppState currentState, bool passthroughHid);

// Lightweight check for Esc during blocking operations like HID typing.
bool isCancelPressed();

}  // namespace KeyboardInput

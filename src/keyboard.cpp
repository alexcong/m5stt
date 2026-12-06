#include "keyboard.h"
#include "hardware.h"

#include <Arduino.h>
#include <M5Cardputer.h>
#include <string.h>

namespace KeyboardInput {

namespace {

constexpr uint8_t HID_MOD_LCTRL  = 0x01;
constexpr uint8_t HID_MOD_LSHIFT = 0x02;
constexpr uint8_t HID_MOD_LALT   = 0x04;
constexpr uint8_t HID_MOD_LGUI   = 0x08;

bool s_prevPttHeld = false;
bool s_kbPttLatched = false;
bool s_prevEsc = false;
bool s_prevEnter = false;
bool s_prevFnD = false;
bool s_prevFnT = false;
bool s_prevFnS = false;
bool s_prevFnR = false;
bool s_prevFnP = false;

// Suppress HID passthrough of combo-triggered keys until all non-modifier keys release
bool s_suppressUntilRelease = false;

bool hasCoordPressed(int col, int row) {
    const auto& kl = M5Cardputer.Keyboard.keyList();
    for (const auto& pt : kl) {
        if (pt.x == col && pt.y == row) return true;
    }
    return false;
}

uint8_t mapCardputerCoordToHid(int col, int row, bool fnHeld) {
    if (row < 0 || row >= 4 || col < 0 || col >= 14) return 0;

    if (row == 0) {
        if (fnHeld) {
            static constexpr uint8_t FN_ROW0[14] = {
                0x29,  // Esc
                0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F,
                0x40, 0x41, 0x42, 0x43, 0x44, 0x45,  // F1..F12
                0x4C   // Delete
            };
            return FN_ROW0[col];
        }
        static constexpr uint8_t ROW0[14] = {
            0x35,
            0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
            0x2D, 0x2E, 0x2A
        };
        return ROW0[col];
    }

    if (row == 1) {
        static constexpr uint8_t ROW1[14] = {
            0x2B,
            0x14, 0x1A, 0x08, 0x15, 0x17, 0x1C, 0x18, 0x0C, 0x12, 0x13,
            0x2F, 0x30, 0x31
        };
        return ROW1[col];
    }

    if (row == 2) {
        if (col == 0 || col == 1) return 0;
        if (fnHeld && col == 11) return 0x52;  // Up
        static constexpr uint8_t ROW2[14] = {
            0x00, 0x00,
            0x04, 0x16, 0x07, 0x09, 0x0A, 0x0B, 0x0D, 0x0E, 0x0F,
            0x33, 0x34, 0x28
        };
        return ROW2[col];
    }

    if (row == 3) {
        if (col <= 2) return 0;
        if (fnHeld) {
            if (col == 10) return 0x50;  // Left
            if (col == 11) return 0x51;  // Down
            if (col == 12) return 0x4F;  // Right
        }
        static constexpr uint8_t ROW3[14] = {
            0x00, 0x00, 0x00,
            0x1D, 0x1B, 0x06, 0x19, 0x05, 0x11, 0x10,
            0x36, 0x37, 0x38, 0x2C
        };
        return ROW3[col];
    }

    return 0;
}

}  // namespace

void init() {
    s_prevPttHeld = false;
    s_kbPttLatched = false;
    s_prevEsc = false;
    s_prevEnter = false;
    s_prevFnD = false;
    s_prevFnT = false;
    s_prevFnS = false;
    s_prevFnR = false;
    s_prevFnP = false;
    s_suppressUntilRelease = false;
}

void drainEvents() {
    for (int i = 0; i < 12; ++i) {
        Hardware::update();
    }
    s_kbPttLatched = false;
    s_suppressUntilRelease = !M5Cardputer.Keyboard.keyList().empty();
}

KeyboardEvents poll(const AppConfig& cfg, AppState currentState, bool passthroughHid) {
    KeyboardEvents ev;
    const auto& st = M5Cardputer.Keyboard.keysState();
    const auto& kl = M5Cardputer.Keyboard.keyList();

    ev.anyKeyHeld = !kl.empty();

    // Release combo-suppression latch once keyboard is fully released
    if (s_suppressUntilRelease && kl.empty()) {
        s_suppressUntilRelease = false;
    }

    // 1. Push-to-talk detection:
    //    Default: BOTH G0 button AND Fn+Space (latched on Space until released).
    bool spaceNow = hasCoordPressed(13, 3) || st.space;
    if (!s_kbPttLatched) {
        if (st.fn && spaceNow) {
            s_kbPttLatched = true;
            s_suppressUntilRelease = true;
        }
    } else if (!spaceNow) {
        s_kbPttLatched = false;
    }

    bool g0Held = (static_cast<PttButtonMode>(cfg.pttButton) != PttButtonMode::KEY_FN_SPACE_ONLY) &&
                  M5Cardputer.BtnA.isPressed();
    bool pttHeld = g0Held || s_kbPttLatched;

    ev.pttHeld = pttHeld;
    ev.pttJustPressed = pttHeld && !s_prevPttHeld;
    ev.pttJustReleased = !pttHeld && s_prevPttHeld;
    s_prevPttHeld = pttHeld;

    if (ev.pttJustPressed || ev.pttJustReleased || !kl.empty()) {
        ev.anyActivity = true;
    }

    // 2. Control hotkeys (edge-triggered, suppress key release leak)
    bool escNow = st.fn && hasCoordPressed(0, 0);
    bool fnDNow = st.fn && hasCoordPressed(4, 2);   // d
    bool fnTNow = st.fn && hasCoordPressed(5, 1);   // t
    bool fnSNow = st.fn && hasCoordPressed(3, 2);   // s
    bool fnRNow = st.fn && hasCoordPressed(4, 1);   // r
    bool fnPNow = st.fn && hasCoordPressed(10, 1);  // p
    bool enterNow = st.enter && !st.fn;

    if (escNow && !s_prevEsc) {
        ev.action = ControlAction::CANCEL;
        if (currentState != AppState::IDLE) s_suppressUntilRelease = true;
    } else if (fnDNow && !s_prevFnD) {
        ev.action = ControlAction::MODE_ENGLISH;
        s_suppressUntilRelease = true;
    } else if (fnTNow && !s_prevFnT) {
        ev.action = ControlAction::MODE_MANDARIN;
        s_suppressUntilRelease = true;
    } else if (fnSNow && !s_prevFnS) {
        ev.action = ControlAction::TOGGLE_SETTINGS;
        s_suppressUntilRelease = true;
    } else if (fnRNow && !s_prevFnR) {
        ev.action = ControlAction::RETRY_LAST;
        s_suppressUntilRelease = true;
    } else if (fnPNow && !s_prevFnP) {
        ev.action = ControlAction::OPEN_PAIRING;
        s_suppressUntilRelease = true;
    } else if (enterNow && !s_prevEnter &&
               (currentState == AppState::RETRY_CONFIRM ||
                currentState == AppState::BLE_PENDING_CONFIRM)) {
        ev.action = ControlAction::CONFIRM;
        s_suppressUntilRelease = true;
    }

    s_prevEsc = escNow;
    s_prevFnD = fnDNow;
    s_prevFnT = fnTNow;
    s_prevFnS = fnSNow;
    s_prevFnR = fnRNow;
    s_prevFnP = fnPNow;
    s_prevEnter = enterNow;

    bool suppressForControl = s_suppressUntilRelease || fnDNow || fnTNow || fnSNow || fnRNow ||
                              fnPNow || s_kbPttLatched || (st.fn && spaceNow);

    if (escNow && currentState != AppState::IDLE) {
        suppressForControl = true;
    }

    if (passthroughHid && !suppressForControl) {
        BleHid::KeyReport rep = {0, 0, {0, 0, 0, 0, 0, 0}};
        if (st.ctrl) rep.modifiers |= HID_MOD_LCTRL;
        if (st.shift) rep.modifiers |= HID_MOD_LSHIFT;
        if (st.alt) rep.modifiers |= HID_MOD_LALT;
        if (st.opt) rep.modifiers |= HID_MOD_LGUI;

        size_t keyIdx = 0;
        for (const auto& pt : kl) {
            if (keyIdx >= 6) break;
            uint8_t hid = mapCardputerCoordToHid(pt.x, pt.y, st.fn);
            if (hid != 0) {
                bool dup = false;
                for (size_t j = 0; j < keyIdx; ++j) {
                    if (rep.keys[j] == hid) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    rep.keys[keyIdx++] = hid;
                }
            }
        }
        ev.hasHidReport = true;
        ev.hidReport = rep;
    }

    return ev;
}

bool isCancelPressed() {
    Hardware::update();
    const auto& st = M5Cardputer.Keyboard.keysState();
    bool cancel = st.fn && hasCoordPressed(0, 0);
    if (cancel) {
        s_suppressUntilRelease = true;
    }
    return cancel;
}

}  // namespace KeyboardInput

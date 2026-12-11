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

// UI key per-coordinate edge detection & repeat state (used in AppState::SETTINGS)
bool s_uiPrevDown[4][14] = {{false}};
int s_uiRepCol = -1;
int s_uiRepRow = -1;
bool s_uiRepFn = false;
UiKeyEvent s_uiRepEvent = {};
uint32_t s_uiRepeatDueMs = 0;

void resetUiKeyState() {
    memset(s_uiPrevDown, 0, sizeof(s_uiPrevDown));
    s_uiRepCol = -1;
    s_uiRepRow = -1;
    s_uiRepFn = false;
    s_uiRepEvent = UiKeyEvent{};
    s_uiRepeatDueMs = 0;
}

bool isModifierCoord(int col, int row) {
    if (row == 2 && (col == 0 || col == 1)) return true;  // Fn, Shift
    if (row == 3 && (col >= 0 && col <= 2)) return true;  // Ctrl, Opt, Alt
    return false;
}

UiKeyEvent translateUiCoord(int col, int row, bool fn, bool shift, bool ctrl) {
    UiKeyEvent ev;
    ev.shift = shift;
    ev.fn = fn;
    ev.ctrl = ctrl;

    if (row < 0 || row >= 4 || col < 0 || col >= 14) return ev;

    if (fn) {
        if (row == 0 && col == 0) {
            ev.type = UiKeyType::ESC;
        } else if (row == 0 && col == 13) {
            ev.type = UiKeyType::DEL;
        } else if (row == 2 && col == 11) {
            ev.type = UiKeyType::UP;
        } else if (row == 3 && col == 10) {
            ev.type = UiKeyType::LEFT;
        } else if (row == 3 && col == 11) {
            ev.type = UiKeyType::DOWN;
        } else if (row == 3 && col == 12) {
            ev.type = UiKeyType::RIGHT;
        } else if (row == 3 && col == 5) {  // Fn + C
            ev.type = UiKeyType::CLEAR_LINE;
        }
        return ev;
    }

    if (ctrl) {
        if (row == 1 && col == 7) {  // Ctrl + U
            ev.type = UiKeyType::CLEAR_LINE;
        }
        return ev;
    }

    if (row == 0 && col == 13) {
        ev.type = UiKeyType::BACKSPACE;
        return ev;
    }
    if (row == 1 && col == 0) {
        ev.type = UiKeyType::TAB;
        return ev;
    }
    if (row == 2 && col == 13) {
        ev.type = UiKeyType::ENTER;
        return ev;
    }

    Point2D_t pt;
    pt.x = col;
    pt.y = row;
    KeyValue_t kv = M5Cardputer.Keyboard.getKeyValue(pt);
    char c = shift ? kv.value_second : kv.value_first;
    if (c >= 0x20 && c <= 0x7E) {
        ev.type = UiKeyType::CHAR;
        ev.ch = c;
    }
    return ev;
}

bool isUiKeyRepeatable(UiKeyType t) {
    return t == UiKeyType::CHAR ||
           t == UiKeyType::BACKSPACE ||
           t == UiKeyType::DEL ||
           t == UiKeyType::UP ||
           t == UiKeyType::DOWN ||
           t == UiKeyType::LEFT ||
           t == UiKeyType::RIGHT;
}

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
    resetUiKeyState();
}

void drainEvents() {
    for (int i = 0; i < 12; ++i) {
        Hardware::update();
    }
    s_kbPttLatched = false;
    resetUiKeyState();
    s_suppressUntilRelease = !M5Cardputer.Keyboard.keyList().empty();
}

void suppressUntilRelease() {
    s_kbPttLatched = false;
    resetUiKeyState();
    if (!M5Cardputer.Keyboard.keyList().empty()) {
        s_suppressUntilRelease = true;
    }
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

    // Dedicated keyboard mode when on-device Settings UI is active:
    // - Never leaks HID keystrokes to host
    // - Never triggers PTT or dictation hotkeys
    // - Only Fn+S closes Settings globally; all other keys route to ev.uiKey
    if (currentState == AppState::SETTINGS) {
        s_kbPttLatched = false;
        s_prevPttHeld = false;

        if (!kl.empty()) {
            ev.anyActivity = true;
        }

        bool fnSNow = st.fn && hasCoordPressed(3, 2);  // Fn + S
        if (fnSNow && !s_prevFnS) {
            ev.action = ControlAction::TOGGLE_SETTINGS;
            s_suppressUntilRelease = true;
            resetUiKeyState();
        }
        s_prevFnS = fnSNow;
        s_prevEsc = st.fn && hasCoordPressed(0, 0);
        s_prevFnD = false;
        s_prevFnT = false;
        s_prevFnR = false;
        s_prevFnP = false;
        s_prevEnter = st.enter && !st.fn;

        // Build current non-modifier key bitmap for clean per-key down-edge detection
        bool curDown[4][14] = {{false}};
        if (!s_suppressUntilRelease && !fnSNow) {
            for (const auto& pt : kl) {
                if (pt.y >= 0 && pt.y < 4 && pt.x >= 0 && pt.x < 14 && !isModifierCoord(pt.x, pt.y)) {
                    curDown[pt.y][pt.x] = true;
                }
            }

            // Prefer the most recently added newly-pressed key (handles fast rollover cleanly)
            int newCol = -1;
            int newRow = -1;
            for (int i = static_cast<int>(kl.size()) - 1; i >= 0; --i) {
                int c = kl[i].x;
                int r = kl[i].y;
                if (r >= 0 && r < 4 && c >= 0 && c < 14 &&
                    !isModifierCoord(c, r) && !s_uiPrevDown[r][c]) {
                    newCol = c;
                    newRow = r;
                    break;
                }
            }

            uint32_t now = millis();
            if (newCol >= 0) {
                UiKeyEvent pressed = translateUiCoord(newCol, newRow, st.fn, st.shift, st.ctrl);
                pressed.isRepeat = false;
                ev.uiKey = pressed;
                if (isUiKeyRepeatable(pressed.type)) {
                    s_uiRepCol = newCol;
                    s_uiRepRow = newRow;
                    s_uiRepFn = st.fn;
                    s_uiRepEvent = pressed;
                    s_uiRepEvent.isRepeat = true;
                    s_uiRepeatDueMs = now + 420UL;
                } else {
                    s_uiRepCol = -1;
                    s_uiRepRow = -1;
                }
            } else if (s_uiRepCol >= 0) {
                // Repeat ONLY if the same key is still down AND Fn state hasn't changed
                if (curDown[s_uiRepRow][s_uiRepCol] && st.fn == s_uiRepFn) {
                    if (static_cast<int32_t>(now - s_uiRepeatDueMs) >= 0) {
                        ev.uiKey = s_uiRepEvent;
                        s_uiRepeatDueMs = now + 65UL;
                    }
                } else {
                    // Key released or modifier changed: cancel repeat without re-firing older held keys
                    s_uiRepCol = -1;
                    s_uiRepRow = -1;
                }
            }
        } else {
            s_uiRepCol = -1;
            s_uiRepRow = -1;
        }

        memcpy(s_uiPrevDown, curDown, sizeof(s_uiPrevDown));
        return ev;
    }

    resetUiKeyState();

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

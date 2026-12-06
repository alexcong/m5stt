#include "ble_hid.h"

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <NimBLEHIDDevice.h>
#include <string.h>

namespace BleHid {

namespace {

// Standard USB/BLE HID Keyboard Report Descriptor (Report ID 1)
const uint8_t KEYBOARD_REPORT_MAP[] = {
    0x05, 0x01,  // Usage Page (Generic Desktop Ctrls)
    0x09, 0x06,  // Usage (Keyboard)
    0xA1, 0x01,  // Collection (Application)
    0x85, 0x01,  //   Report ID (1)
    0x05, 0x07,  //   Usage Page (Kbrd/Keypad)
    0x19, 0xE0,  //   Usage Minimum (0xE0 - Left Control)
    0x29, 0xE7,  //   Usage Maximum (0xE7 - Right GUI)
    0x15, 0x00,  //   Logical Minimum (0)
    0x25, 0x01,  //   Logical Maximum (1)
    0x75, 0x01,  //   Report Size (1)
    0x95, 0x08,  //   Report Count (8)
    0x81, 0x02,  //   Input (Data,Var,Abs) - Modifier byte
    0x95, 0x01,  //   Report Count (1)
    0x75, 0x08,  //   Report Size (8)
    0x81, 0x01,  //   Input (Const,Array,Abs) - Reserved byte
    0x95, 0x05,  //   Report Count (5)
    0x75, 0x01,  //   Report Size (1)
    0x05, 0x08,  //   Usage Page (LEDs)
    0x19, 0x01,  //   Usage Minimum (Num Lock)
    0x29, 0x05,  //   Usage Maximum (Kana)
    0x91, 0x02,  //   Output (Data,Var,Abs) - LED report
    0x95, 0x01,  //   Report Count (1)
    0x75, 0x03,  //   Report Size (3)
    0x91, 0x01,  //   Output (Const,Array,Abs) - LED padding
    0x95, 0x06,  //   Report Count (6)
    0x75, 0x08,  //   Report Size (8)
    0x15, 0x00,  //   Logical Minimum (0)
    0x25, 0x65,  //   Logical Maximum (101)
    0x05, 0x07,  //   Usage Page (Kbrd/Keypad)
    0x19, 0x00,  //   Usage Minimum (0)
    0x29, 0x65,  //   Usage Maximum (101)
    0x81, 0x00,  //   Input (Data,Array,Abs) - 6-key array
    0xC0         // End Collection
};

constexpr uint8_t MOD_LSHIFT = 0x02;

// US ANSI ASCII (0x00..0x7F) -> HID usage code (bit 7 = needs Left Shift)
constexpr uint8_t ASCII_TO_HID[128] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x2A, 0x2B, 0x28, 0x00, 0x00, 0x28, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x29, 0x00, 0x00, 0x00, 0x00,
    0x2C,              // ' '
    0x1E | 0x80,       // !
    0x34 | 0x80,       // "
    0x20 | 0x80,       // #
    0x21 | 0x80,       // $
    0x22 | 0x80,       // %
    0x24 | 0x80,       // &
    0x34,              // '
    0x26 | 0x80,       // (
    0x27 | 0x80,       // )
    0x25 | 0x80,       // *
    0x2E | 0x80,       // +
    0x36,              // ,
    0x2D,              // -
    0x37,              // .
    0x38,              // /
    0x27, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26,
    0x33 | 0x80,       // :
    0x33,              // ;
    0x36 | 0x80,       // <
    0x2E,              // =
    0x37 | 0x80,       // >
    0x38 | 0x80,       // ?
    0x1F | 0x80,       // @
    0x04 | 0x80, 0x05 | 0x80, 0x06 | 0x80, 0x07 | 0x80, 0x08 | 0x80, 0x09 | 0x80,
    0x0A | 0x80, 0x0B | 0x80, 0x0C | 0x80, 0x0D | 0x80, 0x0E | 0x80, 0x0F | 0x80,
    0x10 | 0x80, 0x11 | 0x80, 0x12 | 0x80, 0x13 | 0x80, 0x14 | 0x80, 0x15 | 0x80,
    0x16 | 0x80, 0x17 | 0x80, 0x18 | 0x80, 0x19 | 0x80, 0x1A | 0x80, 0x1B | 0x80,
    0x1C | 0x80, 0x1D | 0x80,
    0x2F,              // [
    0x31,              // backslash
    0x30,              // ]
    0x23 | 0x80,       // ^
    0x2D | 0x80,       // _
    0x35,              // `
    0x04, 0x05, 0x06, 0x07, 0x08, 0x09,
    0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15,
    0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B,
    0x1C, 0x1D,
    0x2F | 0x80,       // {
    0x31 | 0x80,       // |
    0x30 | 0x80,       // }
    0x35 | 0x80,       // ~
    0x00
};

NimBLEServer* s_server = nullptr;
NimBLEHIDDevice* s_hid = nullptr;
NimBLECharacteristic* s_inputKeyboard = nullptr;

volatile bool s_connected = false;
volatile bool s_connectedEvent = false;
volatile bool s_disconnectedEvent = false;
volatile uint32_t s_connGen = 0;
volatile uint8_t s_hostLeds = 0;  // bit 1 (0x02) = Caps Lock

bool s_pairingOpen = false;
uint32_t s_pairingUntilMs = 0;
KeyReport s_lastReport = {0, 0, {0, 0, 0, 0, 0, 0}};

bool notifyWithRetry(const KeyReport& rep, int maxAttempts = 6) {
    if (!s_connected || !s_inputKeyboard) return false;
    s_inputKeyboard->setValue(reinterpret_cast<const uint8_t*>(&rep), sizeof(KeyReport));
    for (int attempt = 0; attempt < maxAttempts; ++attempt) {
        if (!s_connected) return false;
        if (s_inputKeyboard->notify()) {
            return true;
        }
        delay(4);
    }
    return false;
}

class OutputLedCallbacks : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic* pCharacteristic, NimBLEConnInfo& connInfo) override {
        (void)connInfo;
        NimBLEAttValue val = pCharacteristic->getValue();
        if (val.size() >= 1) {
            s_hostLeds = val[0];
        }
    }
};

class HidServerCallbacks : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer* pServer, NimBLEConnInfo& connInfo) override {
        // Security (M1): if we already have bonded hosts and pairing window is closed,
        // reject unbonded peers rather than letting nearby devices hijack HID output.
        int numBonds = NimBLEDevice::getNumBonds();
        bool peerBonded = NimBLEDevice::isBonded(connInfo.getIdAddress()) ||
                          NimBLEDevice::isBonded(connInfo.getAddress());
        if (numBonds > 0 && !s_pairingOpen && !peerBonded) {
            Serial.printf("[BLE] Rejected unbonded peer=%s (press Fn+P to pair new host)\n",
                          connInfo.getAddress().toString().c_str());
            pServer->disconnect(connInfo.getConnHandle());
            return;
        }

        s_connected = true;
        s_connectedEvent = true;
        s_connGen++;
        if (s_pairingOpen && !peerBonded) {
            // Keep pairing open until auth finishes; closes automatically on auth complete
        }
        // Balanced 15-30ms interval for smooth typing + reliable BLE/Wi-Fi coexistence
        pServer->updateConnParams(connInfo.getConnHandle(), 12, 24, 0, 400);
        Serial.printf("[BLE] Connected peer=%s (bonded=%d)\n",
                      connInfo.getAddress().toString().c_str(), peerBonded ? 1 : 0);
    }

    void onDisconnect(NimBLEServer* pServer, NimBLEConnInfo& connInfo, int reason) override {
        (void)pServer;
        (void)connInfo;
        s_connected = false;
        s_disconnectedEvent = true;
        s_connGen++;
        s_hostLeds = 0;
        memset(&s_lastReport, 0, sizeof(s_lastReport));
        Serial.printf("[BLE] Disconnected (reason=%d); restarting advertising...\n", reason);
        NimBLEDevice::startAdvertising();
    }

    void onAuthenticationComplete(NimBLEConnInfo& connInfo) override {
        Serial.printf("[BLE] Auth complete: encrypted=%d bonded=%d\n",
                      connInfo.isEncrypted(), connInfo.isBonded());
        if (connInfo.isBonded() && s_pairingOpen) {
            s_pairingOpen = false;
            Serial.println("[BLE] New host bonded; pairing window closed.");
        }
    }
};

HidServerCallbacks s_serverCallbacks;
OutputLedCallbacks s_ledCallbacks;

}  // namespace

bool init(const char* deviceName) {
    NimBLEDevice::init(deviceName);
    NimBLEDevice::setPower(ESP_PWR_LVL_P6);
    NimBLEDevice::setSecurityAuth(true, false, true);
    NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);

    s_server = NimBLEDevice::createServer();
    s_server->setCallbacks(&s_serverCallbacks);

    s_hid = new NimBLEHIDDevice(s_server);
    s_inputKeyboard = s_hid->getInputReport(1);
    NimBLECharacteristic* outLed = s_hid->getOutputReport(1);
    if (outLed) {
        outLed->setCallbacks(&s_ledCallbacks);
    }

    s_hid->setManufacturer("M5Stack Cardputer ADV");
    s_hid->setPnp(0x02, 0xE502, 0xA111, 0x0100);
    s_hid->setHidInfo(0x00, 0x01);
    s_hid->setReportMap(const_cast<uint8_t*>(KEYBOARD_REPORT_MAP), sizeof(KEYBOARD_REPORT_MAP));
    s_hid->setBatteryLevel(100);

    s_server->start();

    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    adv->setAppearance(HID_KEYBOARD);
    adv->addServiceUUID(s_hid->getHidService()->getUUID());
    adv->enableScanResponse(true);
    adv->setName(deviceName);
    adv->start();

    Serial.printf("[BLE] HID Keyboard advertising as '%s' (addr=%s, bonds=%d)\n",
                  deviceName,
                  NimBLEDevice::getAddress().toString().c_str(),
                  NimBLEDevice::getNumBonds());
    return true;
}

void update() {
    if (s_pairingOpen && static_cast<int32_t>(millis() - s_pairingUntilMs) >= 0) {
        s_pairingOpen = false;
        Serial.println("[BLE] Pairing window timed out.");
    }
}

bool isConnected() {
    return s_connected;
}

uint32_t connectionGeneration() {
    return s_connGen;
}

void openPairingWindow(uint32_t durationMs) {
    s_pairingOpen = true;
    s_pairingUntilMs = millis() + durationMs;
    if (!s_connected) {
        NimBLEDevice::startAdvertising();
    }
    Serial.printf("[BLE] Pairing window open for %us (bonds=%d)\n",
                  static_cast<unsigned>(durationMs / 1000UL),
                  NimBLEDevice::getNumBonds());
}

bool isPairingWindowOpen() {
    return s_pairingOpen;
}

int bondedDeviceCount() {
    return NimBLEDevice::getNumBonds();
}

bool consumeConnectedEvent() {
    if (!s_connectedEvent) return false;
    s_connectedEvent = false;
    return true;
}

bool consumeDisconnectedEvent() {
    if (!s_disconnectedEvent) return false;
    s_disconnectedEvent = false;
    return true;
}

void sendReport(const KeyReport& report) {
    if (!s_connected || !s_inputKeyboard) return;
    if (memcmp(&report, &s_lastReport, sizeof(KeyReport)) == 0) return;

    // Only update s_lastReport after confirmed notify() so failed key-ups retry (fixes H2)
    if (notifyWithRetry(report, 3)) {
        s_lastReport = report;
    }
}

void releaseAll() {
    KeyReport empty = {0, 0, {0, 0, 0, 0, 0, 0}};
    if (s_connected && s_inputKeyboard) {
        notifyWithRetry(empty, 8);
    }
    s_lastReport = empty;
}

bool typeAsciiString(const std::string& text,
                     uint16_t keyDelayMs,
                     NewlineMode nlMode,
                     bool (*cancelCheck)(),
                     size_t* outNextIndex,
                     size_t* outCharsTyped) {
    if (outNextIndex) *outNextIndex = 0;
    if (outCharsTyped) *outCharsTyped = 0;
    if (!s_connected || !s_inputKeyboard) return false;

    releaseAll();
    delay(15);

    const uint16_t halfDelay = (keyDelayMs >= 6) ? (keyDelayMs / 2) : 3;
    size_t typed = 0;

    for (size_t i = 0; i < text.size(); ++i) {
        if (outNextIndex) *outNextIndex = i;
        if (!s_connected) {
            releaseAll();
            if (outCharsTyped) *outCharsTyped = typed;
            return false;
        }
        if (cancelCheck && cancelCheck()) {
            releaseAll();
            if (outCharsTyped) *outCharsTyped = typed;
            return false;
        }

        unsigned char ch = static_cast<unsigned char>(text[i]);
        if (ch >= 128) continue;

        KeyReport press = {0, 0, {0, 0, 0, 0, 0, 0}};

        if (ch == '\n') {
            // Safe newline handling (fixes H8)
            if (nlMode == NewlineMode::SPACE) {
                press.keys[0] = 0x2C;  // Space
            } else if (nlMode == NewlineMode::SHIFT_ENTER) {
                press.modifiers = MOD_LSHIFT;
                press.keys[0] = 0x28;  // Shift+Enter
            } else {
                press.keys[0] = 0x28;  // Literal Enter
            }
        } else {
            uint8_t entry = ASCII_TO_HID[ch];
            if (entry == 0) continue;
            bool needShift = (entry & 0x80) != 0;
            // Respect host Caps Lock LED for alphabetic characters
            bool isAlpha = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
            if (isAlpha && (s_hostLeds & 0x02)) {
                needShift = !needShift;
            }
            press.modifiers = needShift ? MOD_LSHIFT : 0;
            press.keys[0] = entry & 0x7F;
        }

        if (!notifyWithRetry(press, 6)) {
            releaseAll();
            if (outCharsTyped) *outCharsTyped = typed;
            return false;
        }
        delay(halfDelay);

        KeyReport up = {0, 0, {0, 0, 0, 0, 0, 0}};
        if (!notifyWithRetry(up, 8)) {
            if (outCharsTyped) *outCharsTyped = typed;
            return false;
        }
        delay(halfDelay);

        typed++;
        if (outNextIndex) *outNextIndex = i + 1;
        if ((typed % 32) == 0) {
            delay(15);
        }
    }

    s_lastReport = {0, 0, {0, 0, 0, 0, 0, 0}};
    if (outNextIndex) *outNextIndex = text.size();
    if (outCharsTyped) *outCharsTyped = typed;
    return true;
}

void setBatteryLevel(uint8_t percent) {
    if (s_hid) {
        s_hid->setBatteryLevel(percent, false);
    }
}

}  // namespace BleHid

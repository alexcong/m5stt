#include "hardware.h"

#include <Arduino.h>
#include <M5Cardputer.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <esp_chip_info.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace Hardware {

namespace {
bool s_isAdv = false;
uint32_t s_lastActivityMs = 0;
uint32_t s_lastHeapPollMs = 0;
bool s_dimmed = false;
bool s_screenOff = false;
uint8_t s_currentBrightness = 160;
}  // namespace

bool init() {
    auto cfg = M5.config();
    cfg.internal_mic = true;
    cfg.internal_spk = false;  // Dedicated ES8311 I2S bus for reliable mic operation
    cfg.internal_imu = false;
    cfg.internal_rtc = false;
    cfg.clear_display = true;

    M5Cardputer.begin(cfg, true);
    M5Cardputer.Speaker.end();

    M5Cardputer.Display.setRotation(0);
    if (M5Cardputer.Display.width() < M5Cardputer.Display.height()) {
        M5Cardputer.Display.setRotation(1);
    }
    M5Cardputer.Display.setBrightness(s_currentBrightness);
    M5Cardputer.Display.fillScreen(TFT_BLACK);
    Serial.printf("[HW] Display: %dx%d (rot=%d)\n",
                  M5Cardputer.Display.width(),
                  M5Cardputer.Display.height(),
                  M5Cardputer.Display.getRotation());

    auto b = M5.getBoard();
    s_isAdv = (b == m5::board_t::board_M5CardputerADV);

    s_lastActivityMs = millis();
    s_dimmed = false;
    s_screenOff = false;

    Serial.printf("[HW] Board detected: %s (id=%d)\n", boardName(), static_cast<int>(b));
    if (!s_isAdv) {
        Serial.println("[HW] WARNING: Board did not detect as board_M5CardputerADV!");
    }

    esp_chip_info_t chip;
    esp_chip_info(&chip);
    Serial.printf("[HW] Chip: ESP32-S3 rev %d, cores=%d, flash=%uMB, psram=%uB\n",
                  chip.revision,
                  chip.cores,
                  static_cast<unsigned>(ESP.getFlashChipSize() / (1024 * 1024)),
                  static_cast<unsigned>(ESP.getPsramSize()));

    return true;
}

void update() {
    M5.update();
    // Drain up to 10 pending TCA8418 FIFO events per loop so hardware queue never overflows (H3)
    for (int i = 0; i < 10; ++i) {
        M5Cardputer.Keyboard.updateKeyList();
        if (!M5Cardputer.Keyboard.isChange()) {
            break;
        }
    }
    M5Cardputer.Keyboard.updateKeysState();
}

bool isCardputerAdv() {
    return s_isAdv;
}

const char* boardName() {
    switch (M5.getBoard()) {
        case m5::board_t::board_M5CardputerADV:
            return "M5CardputerADV";
        case m5::board_t::board_M5Cardputer:
            return "M5Cardputer";
        default:
            return "Unknown";
    }
}

uint32_t flashSizeBytes() {
    return ESP.getFlashChipSize();
}

uint32_t psramSizeBytes() {
    return ESP.getPsramSize();
}

int getBatteryPercent() {
    int level = M5Cardputer.Power.getBatteryLevel();
    if (level < 0) level = 0;
    if (level > 100) level = 100;
    return level;
}

int getBatteryVoltageMv() {
    return M5Cardputer.Power.getBatteryVoltage();
}

void setBrightness(uint8_t brightness) {
    s_currentBrightness = brightness;
    M5Cardputer.Display.setBrightness(brightness);
}

void notifyUserActivity() {
    s_lastActivityMs = millis();
    if (s_dimmed || s_screenOff) {
        s_dimmed = false;
        s_screenOff = false;
        M5Cardputer.Display.wakeup();
        M5Cardputer.Display.setBrightness(s_currentBrightness);
    }
}

void updatePowerManagement(uint16_t timeoutSec, uint8_t activeBrightness, bool preventDim) {
    s_currentBrightness = activeBrightness;
    if (preventDim || timeoutSec == 0) {
        if (s_dimmed || s_screenOff) {
            notifyUserActivity();
        }
        return;
    }

    uint32_t idleMs = millis() - s_lastActivityMs;
    uint32_t dimMs = static_cast<uint32_t>(timeoutSec) * 1000UL;
    uint32_t offMs = dimMs * 2UL;

    if (idleMs >= offMs && !s_screenOff) {
        s_screenOff = true;
        s_dimmed = true;
        M5Cardputer.Display.setBrightness(0);
        M5Cardputer.Display.sleep();
    } else if (idleMs >= dimMs && !s_dimmed) {
        s_dimmed = true;
        M5Cardputer.Display.setBrightness(16);
    }
}

bool isDisplayDimmed() {
    return s_dimmed;
}

void updateHeapMetrics(TelemetryMetrics& metrics, bool force) {
    uint32_t now = millis();
    if (!force && s_lastHeapPollMs != 0 && (now - s_lastHeapPollMs < 250UL)) {
        return;
    }
    s_lastHeapPollMs = now;
    metrics.freeHeap = ESP.getFreeHeap();
    metrics.minFreeHeap = ESP.getMinFreeHeap();
    metrics.largestFreeBlock = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    metrics.loopStackHighWater = static_cast<uint32_t>(uxTaskGetStackHighWaterMark(nullptr));
}

void printDiagnostics(const TelemetryMetrics& metrics) {
    Serial.printf("[DIAG] board=%s bat=%d%% (%dmV) heap=%u min=%u maxblk=%u stackHwm=%u\n",
                  boardName(),
                  getBatteryPercent(),
                  getBatteryVoltageMv(),
                  static_cast<unsigned>(metrics.freeHeap),
                  static_cast<unsigned>(metrics.minFreeHeap),
                  static_cast<unsigned>(metrics.largestFreeBlock),
                  static_cast<unsigned>(metrics.loopStackHighWater));
    Serial.printf("[DIAG] cycles=%u fail=%u overruns=%u clip=%u ws=%ums recStart=%ums fin=%ums tr=%ums type=%ums\n",
                  static_cast<unsigned>(metrics.totalCycles),
                  static_cast<unsigned>(metrics.failedCycles),
                  static_cast<unsigned>(metrics.audioOverruns),
                  static_cast<unsigned>(metrics.clippingSamples),
                  static_cast<unsigned>(metrics.wsConnectMs),
                  static_cast<unsigned>(metrics.recordStartLatencyMs),
                  static_cast<unsigned>(metrics.finalizeLatencyMs),
                  static_cast<unsigned>(metrics.translateLatencyMs),
                  static_cast<unsigned>(metrics.typeLatencyMs));
}

}  // namespace Hardware

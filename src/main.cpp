#include <Arduino.h>
#include <M5Cardputer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string>
#include <string.h>

#include "app_types.h"
#include "audio_capture.h"
#include "ble_hid.h"
#include "config_manager.h"
#include "display.h"
#include "hardware.h"
#include "keyboard.h"
#include "settings_ui.h"
#include "text_normalizer.h"
#include "transcription.h"
#include "translation.h"
#include "wifi_manager.h"

// Generous 16 KB main loop stack for BLE + Wi-Fi + JSON + display (fixes M5)
SET_LOOP_TASK_STACK_SIZE(16 * 1024);

namespace {

AppConfig g_cfg;
TelemetryMetrics g_metrics;
GeminiTranscriptionProvider g_stt;
TranscriptDeduplicator g_dedup;

AppState g_state = AppState::IDLE;
uint32_t g_stateEnteredMs = 0;
uint32_t g_activeTurnId = 0;
uint32_t g_turnBleGen = 0;

bool g_turnStartedOnApi = false;
bool g_activityEndSent = false;
bool g_bleDroppedDuringTurn = false;
bool g_hasPendingBleText = false;
bool g_audioOverrunNoted = false;
bool g_settingsOpenPending = false;
bool g_pendingApiReconfigure = false;

std::string g_interimText;
std::string g_finalText;
std::string g_lastCompletedText;
std::string g_pendingBleText;
char g_statusMsg[128] = {0};

uint32_t g_lastBatteryUpdateMs = 0;
uint32_t g_lastPrewarmCheckMs = 0;
int g_cachedBatteryPct = 100;

int16_t g_pcmChunk[AudioCapture::CHUNK_SAMPLES];

// Background FreeRTOS WebSocket connect task state (fixes C5 & C6: never blocks keyboard!)
volatile bool g_wsConnectTaskRunning = false;
volatile bool g_wsConnectResult = false;
volatile bool g_wsConnectDoneFlag = false;
TaskHandle_t g_wsConnectHandle = nullptr;

void wsConnectTask(void* arg) {
    (void)arg;
    g_stt.configure(g_cfg, static_cast<DictationMode>(g_cfg.dictationMode));
    bool ok = g_stt.ensureConnected(g_metrics, 8000);
    g_wsConnectResult = ok;
    g_wsConnectDoneFlag = true;
    g_wsConnectTaskRunning = false;
    g_wsConnectHandle = nullptr;
    vTaskDelete(nullptr);
}

bool startBackgroundWsConnect() {
    if (g_wsConnectTaskRunning || Translator::isBusy()) return false;
    if (!WifiManager::isConnected() || !ConfigManager::hasApiKey(g_cfg)) return false;
    if (g_stt.isReady() && !g_stt.needsRenewal()) return true;

    g_wsConnectDoneFlag = false;
    g_wsConnectResult = false;
    g_wsConnectTaskRunning = true;

    BaseType_t rc = xTaskCreatePinnedToCore(
        wsConnectTask, "ws_conn", 10240, nullptr, 1, &g_wsConnectHandle, 0);
    if (rc != pdPASS) {
        g_wsConnectTaskRunning = false;
        Serial.println("[GEMINI] ERROR: Failed to create ws_conn task");
        return false;
    }
    return true;
}

void waitForWsConnectTask(uint32_t maxWaitMs) {
    uint32_t t0 = millis();
    while (g_wsConnectTaskRunning && (millis() - t0 < maxWaitMs)) {
        delay(10);
    }
}

void setState(AppState next, const char* status = nullptr) {
    if (g_state != next) {
        if (g_state == AppState::IDLE && next != AppState::IDLE) {
            BleHid::releaseAll();
        }
        Serial.printf("[STATE] %s -> %s%s%s\n",
                      appStateName(g_state),
                      appStateName(next),
                      status ? " : " : "",
                      status ? status : "");
        g_state = next;
        g_stateEnteredMs = millis();
    }
    if (status) {
        strncpy(g_statusMsg, status, sizeof(g_statusMsg) - 1);
        g_statusMsg[sizeof(g_statusMsg) - 1] = '\0';
    } else if (next == AppState::IDLE) {
        g_statusMsg[0] = '\0';
    }
}

void renderUi(bool force = false) {
    Hardware::updateHeapMetrics(g_metrics, force);

    DisplayModel dm;
    dm.state = g_state;
    dm.mode = static_cast<DictationMode>(g_cfg.dictationMode);
    dm.bleConnected = BleHid::isConnected();
    dm.blePairingWindow = BleHid::isPairingWindowOpen();
    dm.wifiConnected = WifiManager::isConnected();
    dm.apiState = g_wsConnectTaskRunning ? ApiConnState::CONNECTING : g_stt.state();
    dm.batteryPercent = g_cachedBatteryPct;
    dm.elapsedMs = millis() - g_stateEnteredMs;
    dm.micLevel = AudioCapture::currentRmsNormalized();
    dm.micClipping = AudioCapture::hadRecentClipping();
    dm.interimText = g_interimText.c_str();
    dm.finalPreview = (g_state == AppState::RETRY_CONFIRM)
                          ? g_lastCompletedText.c_str()
                          : (g_state == AppState::BLE_PENDING_CONFIRM
                                 ? g_pendingBleText.c_str()
                                 : g_finalText.c_str());
    dm.statusLine = g_statusMsg;
    dm.config = &g_cfg;
    dm.freeHeapKb = g_metrics.freeHeap / 1024;
    dm.typingDelayMs = g_cfg.typingDelayMs;

    DisplayUI::render(dm, force);
}

void applyPendingApiReconfigure() {
    if (g_wsConnectTaskRunning) return;
    if (!g_pendingApiReconfigure && !SettingsUI::hasApiConfigChanged()) return;
    SettingsUI::clearApiConfigChanged();
    g_pendingApiReconfigure = false;
    g_stt.configure(g_cfg, static_cast<DictationMode>(g_cfg.dictationMode));
    g_stt.disconnect();
    g_stt.clearIdleClosed();
    g_stt.resetBackoff();
}

void openSettingsUiNow() {
    g_settingsOpenPending = false;
    g_stt.disconnect();
    SettingsUI::enter(g_cfg);
    setState(AppState::SETTINGS);
    renderUi(true);
}

void closeSettingsUi() {
    if (SettingsUI::hasApiConfigChanged()) {
        g_pendingApiReconfigure = true;
    }
    SettingsUI::exit(g_cfg);
    applyPendingApiReconfigure();
    Hardware::setBrightness(g_cfg.displayBrightness);
    KeyboardInput::suppressUntilRelease();
    setState(AppState::IDLE);
    renderUi(true);
}

void cancelActiveDictation() {
    if (g_activeTurnId != 0) {
        g_dedup.markCancelled(g_activeTurnId);
    }
    AudioCapture::stop(false);
    Translator::cancel();
    if (!g_wsConnectTaskRunning) {
        g_stt.disconnect();
        g_stt.resetTurn();
    }
    g_interimText.clear();
    g_finalText.clear();
    g_turnStartedOnApi = false;
    g_activityEndSent = false;
    g_bleDroppedDuringTurn = false;
    setState(AppState::CANCELLED, "Dictation cancelled.");
    renderUi(true);
}

void beginDictationRecording() {
    uint32_t t0 = millis();
    if (!WifiManager::isConnected()) {
        setState(AppState::ERROR, "Wi-Fi not connected");
        renderUi(true);
        return;
    }
    if (!ConfigManager::hasApiKey(g_cfg)) {
        setState(AppState::ERROR, "API key missing (Fn+S)");
        renderUi(true);
        return;
    }
    if (Translator::isBusy()) {
        setState(AppState::ERROR, "Previous translation busy");
        renderUi(true);
        return;
    }

    g_activeTurnId = g_dedup.nextTurnId();
    g_turnBleGen = BleHid::connectionGeneration();
    g_metrics.totalCycles++;
    g_interimText.clear();
    g_finalText.clear();
    g_turnStartedOnApi = false;
    g_activityEndSent = false;
    g_bleDroppedDuringTurn = false;
    g_audioOverrunNoted = false;

    if (!g_wsConnectTaskRunning) {
        g_stt.configure(g_cfg, static_cast<DictationMode>(g_cfg.dictationMode));
        g_stt.clearIdleClosed();
        g_stt.resetBackoff();
    }

    // Start mic immediately so initial speech buffers while WS finishes connecting (if cold)
    if (!AudioCapture::start()) {
        g_metrics.failedCycles++;
        setState(AppState::ERROR, "Microphone init failed");
        renderUi(true);
        return;
    }

    setState(AppState::RECORDING, "Listening...");
    g_metrics.recordStartLatencyMs = millis() - t0;
    renderUi(true);

    if (!g_wsConnectTaskRunning && g_stt.isReady() && !g_stt.needsRenewal()) {
        if (g_stt.beginTurn()) {
            g_turnStartedOnApi = true;
            g_metrics.recordStartLatencyMs = millis() - t0;
            Serial.printf("[REC] Turn %u started on pre-warmed session in %ums\n",
                          static_cast<unsigned>(g_activeTurnId),
                          static_cast<unsigned>(g_metrics.recordStartLatencyMs));
        }
    } else if (!g_wsConnectTaskRunning) {
        // Kick off background non-blocking connect while audio buffers in 1.68s ring
        startBackgroundWsConnect();
    }
}

void finishRecordingAndFinalize() {
    // Capture 180ms trailing speech tail before stopping mic (fixes H7)
    AudioCapture::stop(true);

    // If background connect was still running on a cold quick tap, wait cleanly for it
    if (g_wsConnectTaskRunning) {
        setState(AppState::FINALIZING, "Connecting API...");
        renderUi(true);
        uint32_t waitT0 = millis();
        while (g_wsConnectTaskRunning && (millis() - waitT0 < 8000UL)) {
            if (KeyboardInput::isCancelPressed()) {
                cancelActiveDictation();
                return;
            }
            delay(10);
        }
    }

    if (AudioCapture::overrunCount() > 0) {
        g_metrics.audioOverruns += AudioCapture::overrunCount();
        Serial.printf("[REC] Notice: %u audio chunk overrun(s); sending captured audio.\n",
                      static_cast<unsigned>(AudioCapture::overrunCount()));
    }

    if (g_turnStartedOnApi) {
        // Turn already started: NEVER reconnect and send truncated tail if stream died (fixes H5)
        if (g_stt.state() == ApiConnState::STREAMING) {
            bool sendOk = true;
            while (AudioCapture::popChunk(g_pcmChunk, AudioCapture::CHUNK_SAMPLES)) {
                if (!g_stt.sendAudio(g_pcmChunk, AudioCapture::CHUNK_SAMPLES)) {
                    sendOk = false;
                    break;
                }
            }
            if (sendOk && g_stt.endTurn()) {
                g_activityEndSent = true;
            }
        }
    } else if (!g_wsConnectTaskRunning && g_stt.isReady()) {
        // Cold connection just finished: start turn, flush buffered audio, end turn
        if (g_stt.beginTurn()) {
            g_turnStartedOnApi = true;
            bool sendOk = true;
            while (AudioCapture::popChunk(g_pcmChunk, AudioCapture::CHUNK_SAMPLES)) {
                if (!g_stt.sendAudio(g_pcmChunk, AudioCapture::CHUNK_SAMPLES)) {
                    sendOk = false;
                    break;
                }
            }
            if (sendOk && g_stt.endTurn()) {
                g_activityEndSent = true;
            }
        }
    }

    if (!g_activityEndSent) {
        g_metrics.failedCycles++;
        if (!g_wsConnectTaskRunning) g_stt.disconnect();
        setState(AppState::ERROR, g_stt.lastError()[0] ? g_stt.lastError() : "Stream failed");
        renderUi(true);
        return;
    }

    setState(AppState::FINALIZING, "Finalizing...");
    renderUi(true);
}

void finalizeAndTypeNormalized(const std::string& rawText) {
    std::string normalized = TextNormalizer::normalizeForHid(rawText);
    if (normalized.empty()) {
        setState(AppState::IDLE, "No speech detected");
        renderUi(true);
        return;
    }

    if (!g_dedup.shouldAcceptAndCommit(g_activeTurnId, normalized)) {
        Serial.println("[STT] Duplicate or cancelled transcript suppressed.");
        setState(AppState::IDLE);
        renderUi(true);
        return;
    }

    g_finalText = normalized;
    g_lastCompletedText = normalized;

    // Check BLE connection generation right before typing to catch drops/reconnects
    // during async translation or finalization (fixes H4).
    bool bleChanged = (BleHid::connectionGeneration() != g_turnBleGen);
    if (!BleHid::isConnected() || g_bleDroppedDuringTurn || bleChanged) {
        g_pendingBleText = normalized;
        g_hasPendingBleText = true;
        if (BleHid::isConnected()) {
            setState(AppState::BLE_PENDING_CONFIRM, "Confirm send?");
        } else {
            setState(AppState::ERROR, "BLE disconnected (text held)");
        }
        renderUi(true);
        return;
    }

    setState(AppState::TYPING, "Typing...");
    renderUi(true);

    uint32_t t0 = millis();
    size_t nextIdx = 0;
    size_t typedCount = 0;
    NewlineMode nlMode = static_cast<NewlineMode>(g_cfg.newlineMode);
    bool ok = BleHid::typeAsciiString(
        g_finalText, g_cfg.typingDelayMs, nlMode, &KeyboardInput::isCancelPressed, &nextIdx, &typedCount);
    g_metrics.typeLatencyMs = millis() - t0;
    KeyboardInput::drainEvents();  // Prevent TCA8418 FIFO phantom keys after typing (H3)

    if (!ok) {
        if (!BleHid::isConnected()) {
            // Retain ONLY the untyped remainder so already-typed text isn't duplicated (H4)
            if (nextIdx < g_finalText.size()) {
                g_pendingBleText = g_finalText.substr(nextIdx);
                g_hasPendingBleText = true;
            }
            setState(AppState::ERROR, "BLE dropped (remainder held)");
        } else {
            char msg[48];
            snprintf(msg, sizeof(msg), "Cancelled after %u chars", static_cast<unsigned>(typedCount));
            setState(AppState::CANCELLED, msg);
        }
        renderUi(true);
        return;
    }

    char doneInfo[64];
    snprintf(doneInfo, sizeof(doneInfo), "%u chars | fin:%ums type:%ums",
             static_cast<unsigned>(typedCount),
             static_cast<unsigned>(g_metrics.finalizeLatencyMs),
             static_cast<unsigned>(g_metrics.typeLatencyMs));
    setState(AppState::COMPLETED, doneInfo);
    renderUi(true);

    // Pre-warm next clean session in the background right away for fast back-to-back dictation (C5)
    startBackgroundWsConnect();
}

void deliverFinalText(const std::string& rawFinal) {
    // Close WebSocket immediately:
    // 1. Next dictation starts with a blank SMART-mode context (no cumulative duplication).
    // 2. Frees ~44 KB TLS RAM before optional Mode C REST translation.
    if (!g_wsConnectTaskRunning) {
        g_stt.disconnect();
    }

    if (rawFinal.empty()) {
        setState(AppState::IDLE, "No speech detected");
        renderUi(true);
        return;
    }

    // Mode C: non-blocking async Mandarin->English translation (fixes M7)
    if (static_cast<DictationMode>(g_cfg.dictationMode) == DictationMode::MANDARIN_TO_ENGLISH) {
        if (!Translator::startAsync(g_cfg, rawFinal)) {
            g_metrics.failedCycles++;
            setState(AppState::ERROR, "Failed to start translator");
            renderUi(true);
            return;
        }
        setState(AppState::TRANSLATING, "Translating to EN...");
        renderUi(true);
        return;
    }

    finalizeAndTypeNormalized(rawFinal);
}

void executeConfirmedType(const std::string& text) {
    if (!BleHid::isConnected()) {
        setState(AppState::ERROR, "BLE not connected");
        renderUi(true);
        return;
    }
    g_finalText = text;
    setState(AppState::TYPING, "Typing...");
    renderUi(true);

    uint32_t t0 = millis();
    size_t nextIdx = 0;
    size_t typedCount = 0;
    NewlineMode nlMode = static_cast<NewlineMode>(g_cfg.newlineMode);
    bool ok = BleHid::typeAsciiString(
        g_finalText, g_cfg.typingDelayMs, nlMode, &KeyboardInput::isCancelPressed, &nextIdx, &typedCount);
    g_metrics.typeLatencyMs = millis() - t0;
    KeyboardInput::drainEvents();

    if (ok) {
        g_hasPendingBleText = false;
        g_pendingBleText.clear();
        char info[64];
        snprintf(info, sizeof(info), "Inserted %u chars (%ums)",
                 static_cast<unsigned>(typedCount),
                 static_cast<unsigned>(g_metrics.typeLatencyMs));
        setState(AppState::COMPLETED, info);
    } else if (!BleHid::isConnected() && nextIdx < g_finalText.size()) {
        g_pendingBleText = g_finalText.substr(nextIdx);
        g_hasPendingBleText = true;
        setState(AppState::ERROR, "BLE dropped (remainder held)");
    } else {
        char msg[48];
        snprintf(msg, sizeof(msg), "Cancelled after %u chars", static_cast<unsigned>(typedCount));
        setState(AppState::CANCELLED, msg);
    }
    renderUi(true);
}

// Non-blocking Serial CLI with strict state guards (fixes M4)
void pollSerialCli() {
    static char lineBuf[640];
    static size_t linePos = 0;

    while (Serial.available() > 0) {
        char c = static_cast<char>(Serial.read());
        if (c == '\r') continue;
        if (c == '\n') {
            lineBuf[linePos] = '\0';
            linePos = 0;
            if (lineBuf[0] == '\0') continue;

            const bool safeIdle = (g_state == AppState::IDLE) &&
                                  !g_wsConnectTaskRunning &&
                                  !Translator::isBusy();

            if (strcmp(lineBuf, "help") == 0) {
                Serial.println(
                    "[CLI] Commands:\n"
                    "  diag                          - Print hardware, heap, stack, latency telemetry\n"
                    "  cfg                           - Print sanitized config (no secrets)\n"
                    "  mictest [ms]                  - Probe ES8311 mic levels (IDLE only)\n"
                    "  ble                           - Show BLE HID status & bonds\n"
                    "  pair                          - Open 60s BLE pairing window\n"
                    "  connect                       - Test Gemini WSS connect (IDLE only)\n"
                    "  set wifi <0-2> <ssid> [pass]               - Set PSK/Open Wi-Fi slot\n"
                    "  set wifi-ent <0-2> <peap|ttls> <ssid> <u> <p> - Set Enterprise Wi-Fi slot\n"
                    "  set key <api_key_or_token>                 - Set API key/token (not echoed)\n"
                    "  set auth <0|1|2|3>                         - 0=query, 1=header, 2=Bearer, 3=Token\n"
                    "  set txmodel <model_id>                     - Set Live transcription model\n"
                    "  set trmodel <model_id>                     - Set REST translation model\n"
                    "  set mode <en|zh>                           - Switch dictation mode\n"
                    "  set nl <0|1|2>                             - Newlines: 0=Space, 1=Shift+Enter, 2=Enter\n"
                    "  set speed <ms>                             - Set HID typing delay (4-80ms)\n"
                    "  set logtx <0|1>                            - Toggle transcript serial logging\n"
                    "  save | reset | reboot");
            } else if (strcmp(lineBuf, "diag") == 0) {
                Hardware::updateHeapMetrics(g_metrics, true);
                Hardware::printDiagnostics(g_metrics);
                Serial.printf("[DIAG] state=%s ble=%d(bonds=%d,pair=%d) wifi=%d(%s rssi=%d) api=%d(connTask=%d)\n",
                              appStateName(g_state),
                              BleHid::isConnected() ? 1 : 0,
                              BleHid::bondedDeviceCount(),
                              BleHid::isPairingWindowOpen() ? 1 : 0,
                              WifiManager::isConnected() ? 1 : 0,
                              WifiManager::localIp(),
                              WifiManager::rssi(),
                              static_cast<int>(g_stt.state()),
                              g_wsConnectTaskRunning ? 1 : 0);
            } else if (strcmp(lineBuf, "cfg") == 0) {
                ConfigManager::printSanitized(g_cfg);
            } else if (strncmp(lineBuf, "mictest", 7) == 0) {
                if (!safeIdle) {
                    Serial.println("[CLI] Busy: mictest only allowed in IDLE.");
                } else {
                    uint32_t ms = 2000;
                    if (lineBuf[7] == ' ') {
                        int v = atoi(lineBuf + 8);
                        if (v >= 300 && v <= 10000) ms = static_cast<uint32_t>(v);
                    }
                    AudioCapture::runHardwareProbe(ms, g_metrics);
                }
            } else if (strcmp(lineBuf, "ble") == 0) {
                Serial.printf("[CLI] BLE HID connected=%d bonds=%d pairingOpen=%d\n",
                              BleHid::isConnected() ? 1 : 0,
                              BleHid::bondedDeviceCount(),
                              BleHid::isPairingWindowOpen() ? 1 : 0);
            } else if (strcmp(lineBuf, "pair") == 0) {
                BleHid::openPairingWindow(60000UL);
                renderUi(true);
            } else if (strcmp(lineBuf, "connect") == 0) {
                if (!safeIdle) {
                    Serial.println("[CLI] Busy: connect only allowed in IDLE.");
                } else if (!WifiManager::isConnected()) {
                    Serial.println("[CLI] Wi-Fi not connected.");
                } else {
                    g_stt.clearIdleClosed();
                    g_stt.resetBackoff();
                    startBackgroundWsConnect();
                    Serial.println("[CLI] Started background Gemini connect (check 'diag').");
                }
            } else if (strncmp(lineBuf, "set wifi ", 9) == 0) {
                char* p = lineBuf + 9;
                int slot = atoi(p);
                char* sp1 = strchr(p, ' ');
                if (slot >= 0 && slot < static_cast<int>(MAX_WIFI_SLOTS) && sp1) {
                    sp1++;
                    char* sp2 = strchr(sp1, ' ');
                    if (sp2) {
                        *sp2 = '\0';
                        sp2++;
                    }
                    const char* passArg = sp2 ? sp2 : "";
                    if (!ConfigManager::isValidWifiPsk(passArg)) {
                        Serial.println("[CLI] Invalid PSK: must be empty (open), 8-63 ASCII, or 64 hex chars.");
                    } else {
                        strncpy(g_cfg.wifi[slot].ssid, sp1, sizeof(g_cfg.wifi[slot].ssid) - 1);
                        g_cfg.wifi[slot].ssid[sizeof(g_cfg.wifi[slot].ssid) - 1] = '\0';
                        strncpy(g_cfg.wifi[slot].password, passArg, sizeof(g_cfg.wifi[slot].password) - 1);
                        g_cfg.wifi[slot].password[sizeof(g_cfg.wifi[slot].password) - 1] = '\0';
                        g_cfg.wifi[slot].username[0] = '\0';
                        g_cfg.wifi[slot].authType = static_cast<uint8_t>(WifiAuthType::PSK);
                        if (ConfigManager::save(g_cfg)) {
                            WifiManager::connectSlot(static_cast<size_t>(slot));
                            Serial.printf("[CLI] Wi-Fi slot %d updated & saved (ssid='%s', PSK/Open).\n",
                                          slot, g_cfg.wifi[slot].ssid);
                        } else {
                            Serial.println("[CLI] ERROR: Failed to save Wi-Fi config to NVS.");
                        }
                    }
                } else {
                    Serial.println("[CLI] Usage: set wifi <0-2> <ssid> [pass]");
                }
            } else if (strncmp(lineBuf, "set wifi-ent ", 13) == 0) {
                char* p = lineBuf + 13;
                int slot = atoi(p);
                char* sp1 = strchr(p, ' ');
                char* sp2 = sp1 ? strchr(sp1 + 1, ' ') : nullptr;
                char* sp3 = sp2 ? strchr(sp2 + 1, ' ') : nullptr;
                char* sp4 = sp3 ? strchr(sp3 + 1, ' ') : nullptr;
                if (slot >= 0 && slot < static_cast<int>(MAX_WIFI_SLOTS) && sp1 && sp2 && sp3 && sp4) {
                    *sp2 = '\0';
                    *sp3 = '\0';
                    *sp4 = '\0';
                    const char* proto = sp1 + 1;
                    const char* ssid = sp2 + 1;
                    const char* user = sp3 + 1;
                    const char* pass = sp4 + 1;
                    WifiAuthType auth = (strcmp(proto, "ttls") == 0)
                                            ? WifiAuthType::EAP_TTLS
                                            : WifiAuthType::EAP_PEAP;
                    strncpy(g_cfg.wifi[slot].ssid, ssid, sizeof(g_cfg.wifi[slot].ssid) - 1);
                    g_cfg.wifi[slot].ssid[sizeof(g_cfg.wifi[slot].ssid) - 1] = '\0';
                    strncpy(g_cfg.wifi[slot].username, user, sizeof(g_cfg.wifi[slot].username) - 1);
                    g_cfg.wifi[slot].username[sizeof(g_cfg.wifi[slot].username) - 1] = '\0';
                    strncpy(g_cfg.wifi[slot].password, pass, sizeof(g_cfg.wifi[slot].password) - 1);
                    g_cfg.wifi[slot].password[sizeof(g_cfg.wifi[slot].password) - 1] = '\0';
                    g_cfg.wifi[slot].authType = static_cast<uint8_t>(auth);
                    ConfigManager::save(g_cfg);
                    WifiManager::connectSlot(static_cast<size_t>(slot));
                    Serial.printf("[CLI] Wi-Fi slot %d updated & saved (ssid='%s', %s).\n",
                                  slot, g_cfg.wifi[slot].ssid,
                                  auth == WifiAuthType::EAP_TTLS ? "TTLS" : "PEAP");
                } else {
                    Serial.println("[CLI] Usage: set wifi-ent <0-2> <peap|ttls> <ssid> <user> <pass>");
                }
            } else if (strncmp(lineBuf, "set key ", 8) == 0) {
                const char* key = lineBuf + 8;
                strncpy(g_cfg.apiKey, key, sizeof(g_cfg.apiKey) - 1);
                g_cfg.apiKey[sizeof(g_cfg.apiKey) - 1] = '\0';
                ConfigManager::save(g_cfg);
                if (!g_wsConnectTaskRunning) {
                    g_stt.disconnect();
                    g_stt.clearIdleClosed();
                    g_stt.resetBackoff();
                }
                Serial.printf("[CLI] API credential updated & saved (len=%u).\n",
                              static_cast<unsigned>(strlen(g_cfg.apiKey)));
            } else if (strncmp(lineBuf, "set auth ", 9) == 0) {
                int v = atoi(lineBuf + 9);
                if (v >= 0 && v <= 3) {
                    g_cfg.authMode = static_cast<uint8_t>(v);
                    ConfigManager::save(g_cfg);
                    if (!g_wsConnectTaskRunning) g_stt.disconnect();
                    Serial.printf("[CLI] authMode=%d saved.\n", v);
                }
            } else if (strncmp(lineBuf, "set txmodel ", 12) == 0) {
                const char* m = lineBuf + 12;
                if (!ConfigManager::isValidModelName(m)) {
                    Serial.println("[CLI] Invalid model name (allowed: A-Z a-z 0-9 . _ / -).");
                } else {
                    strncpy(g_cfg.transcribeModel, m, sizeof(g_cfg.transcribeModel) - 1);
                    g_cfg.transcribeModel[sizeof(g_cfg.transcribeModel) - 1] = '\0';
                    ConfigManager::save(g_cfg);
                    g_pendingApiReconfigure = true;
                    applyPendingApiReconfigure();
                    Serial.printf("[CLI] transcribeModel='%s' saved.\n", g_cfg.transcribeModel);
                }
            } else if (strncmp(lineBuf, "set trmodel ", 12) == 0) {
                const char* m = lineBuf + 12;
                if (!ConfigManager::isValidModelName(m)) {
                    Serial.println("[CLI] Invalid model name (allowed: A-Z a-z 0-9 . _ / -).");
                } else {
                    strncpy(g_cfg.translateModel, m, sizeof(g_cfg.translateModel) - 1);
                    g_cfg.translateModel[sizeof(g_cfg.translateModel) - 1] = '\0';
                    ConfigManager::save(g_cfg);
                    Serial.printf("[CLI] translateModel='%s' saved.\n", g_cfg.translateModel);
                }
            } else if (strncmp(lineBuf, "set mode ", 9) == 0) {
                if (strcmp(lineBuf + 9, "zh") == 0) {
                    g_cfg.dictationMode = static_cast<uint8_t>(DictationMode::MANDARIN_TO_ENGLISH);
                } else {
                    g_cfg.dictationMode = static_cast<uint8_t>(DictationMode::ENGLISH_SMART);
                }
                if (!g_wsConnectTaskRunning) {
                    g_stt.configure(g_cfg, static_cast<DictationMode>(g_cfg.dictationMode));
                }
                ConfigManager::save(g_cfg);
                Serial.printf("[CLI] Mode=%s saved.\n",
                              dictationModeShort(static_cast<DictationMode>(g_cfg.dictationMode)));
                renderUi(true);
            } else if (strncmp(lineBuf, "set nl ", 7) == 0) {
                int v = constrain(atoi(lineBuf + 7), 0, 2);
                g_cfg.newlineMode = static_cast<uint8_t>(v);
                ConfigManager::save(g_cfg);
                Serial.printf("[CLI] newlineMode=%d saved.\n", v);
            } else if (strncmp(lineBuf, "set speed ", 10) == 0) {
                int v = constrain(atoi(lineBuf + 10), 4, 80);
                g_cfg.typingDelayMs = static_cast<uint16_t>(v);
                ConfigManager::save(g_cfg);
                Serial.printf("[CLI] typingDelayMs=%d saved.\n", v);
            } else if (strncmp(lineBuf, "set logtx ", 10) == 0) {
                g_cfg.logTranscripts = (atoi(lineBuf + 10) != 0) ? 1 : 0;
                ConfigManager::save(g_cfg);
                Serial.printf("[CLI] logTranscripts=%u saved.\n", static_cast<unsigned>(g_cfg.logTranscripts));
            } else if (strcmp(lineBuf, "save") == 0) {
                ConfigManager::save(g_cfg);
            } else if (strcmp(lineBuf, "reset") == 0) {
                if (!safeIdle) {
                    Serial.println("[CLI] Busy: reset only allowed in IDLE.");
                } else {
                    g_stt.disconnect();
                    WifiManager::disconnect();
                    ConfigManager::resetDefaults(g_cfg);
                    Serial.println("[CLI] Config reset to defaults.");
                }
            } else if (strcmp(lineBuf, "reboot") == 0) {
                Serial.println("[CLI] Rebooting...");
                delay(100);
                ESP.restart();
            } else {
                Serial.println("[CLI] Unknown command. Type 'help'.");
            }
        } else if (linePos + 1 < sizeof(lineBuf)) {
            lineBuf[linePos++] = c;
        }
    }
}

}  // namespace

void setup() {
    Serial.begin(115200);
    // Prevent USB CDC writes from blocking when no serial monitor is attached
    Serial.setTxTimeoutMs(0);
    uint32_t waitSer = millis();
    while (!Serial && (millis() - waitSer < 1500)) {
        delay(10);
    }

    Serial.println("\n========================================");
    Serial.printf("M5Stack Cardputer ADV AI Dictation v%s\n", M5STT_FW_VERSION);
    Serial.println("========================================");

    Hardware::init();
    DisplayUI::init();
    ConfigManager::load(g_cfg);
    ConfigManager::printSanitized(g_cfg);
    Hardware::setBrightness(g_cfg.displayBrightness);

    KeyboardInput::init();
    AudioCapture::init();
    BleHid::init("Cardputer ADV AI");
    WifiManager::init(g_cfg);
    g_stt.configure(g_cfg, static_cast<DictationMode>(g_cfg.dictationMode));

    g_cachedBatteryPct = Hardware::getBatteryPercent();
    BleHid::setBatteryLevel(static_cast<uint8_t>(g_cachedBatteryPct));

    Hardware::updateHeapMetrics(g_metrics, true);
    Hardware::printDiagnostics(g_metrics);

    setState(AppState::IDLE);
    renderUi(true);
}

void loop() {
    Hardware::update();
    BleHid::update();
    WifiManager::update(g_cfg);
    pollSerialCli();

    // Free WSS TLS heap immediately when Wi-Fi drops (leaves headroom for EAP TLS handshake)
    if (WifiManager::consumeDisconnectedEvent()) {
        if (!g_wsConnectTaskRunning &&
            g_state != AppState::RECORDING &&
            g_state != AppState::FINALIZING) {
            g_stt.disconnect();
        }
        renderUi(true);
    }

    // Refresh UI when a background WebSocket connect completes (and fulfill deferred actions)
    if (g_wsConnectDoneFlag) {
        g_wsConnectDoneFlag = false;
        applyPendingApiReconfigure();
        if (g_settingsOpenPending && !g_wsConnectTaskRunning && !Translator::isBusy() &&
            (g_state == AppState::IDLE || g_state == AppState::COMPLETED || g_state == AppState::ERROR)) {
            openSettingsUiNow();
        } else {
            renderUi(true);
        }
    }

    // Handle BLE connect / disconnect transitions
    if (BleHid::consumeDisconnectedEvent()) {
        if (g_state == AppState::RECORDING || g_state == AppState::FINALIZING ||
            g_state == AppState::TRANSLATING || g_state == AppState::TYPING) {
            g_bleDroppedDuringTurn = true;
        }
        renderUi(true);
    }
    if (BleHid::consumeConnectedEvent()) {
        if (g_hasPendingBleText && g_state == AppState::IDLE) {
            setState(AppState::BLE_PENDING_CONFIRM, "BLE reconnected");
        }
        renderUi(true);
    }

    // Update on-device Settings UI (async Wi-Fi scan completion, toast timer, live status)
    if (g_state == AppState::SETTINGS) {
        SettingsUI::update(g_cfg);
    }

    // Poll keyboard & push-to-talk (NEVER blocked by Wi-Fi or TLS connect!)
    bool allowHidPassthrough = (g_state == AppState::IDLE || g_state == AppState::COMPLETED);
    KeyboardEvents kev = KeyboardInput::poll(g_cfg, g_state, allowHidPassthrough);

    if (kev.anyActivity) {
        Hardware::notifyUserActivity();
        // Wake idle-closed API session on explicit user activity
        if (!g_wsConnectTaskRunning && g_stt.wasIdleClosed()) {
            g_stt.clearIdleClosed();
        }
        if (g_state == AppState::COMPLETED && kev.hasHidReport &&
            (kev.hidReport.modifiers != 0 || kev.hidReport.keys[0] != 0)) {
            setState(AppState::IDLE);
        }
        if (g_state == AppState::ERROR && !kev.pttHeld &&
            (kev.action == ControlAction::CANCEL || kev.action == ControlAction::TOGGLE_SETTINGS)) {
            setState(AppState::IDLE);
            renderUi(true);
        }
    }

    // Route UI keys to on-device Settings UI
    if (g_state == AppState::SETTINGS && kev.uiKey.type != UiKeyType::NONE) {
        SettingsUI::handleKey(g_cfg, kev.uiKey);
        if (SettingsUI::hasApiConfigChanged()) {
            g_pendingApiReconfigure = true;
            applyPendingApiReconfigure();
        }
        if (SettingsUI::consumeCloseRequested()) {
            closeSettingsUi();
        }
    }

    // Forward physical keyboard HID reports in IDLE mode (works even without Wi-Fi!)
    if (allowHidPassthrough && kev.hasHidReport && g_state == AppState::IDLE) {
        BleHid::sendReport(kev.hidReport);
    }

    // Handle global control hotkeys
    switch (kev.action) {
        case ControlAction::CANCEL:
            g_settingsOpenPending = false;
            if (g_state == AppState::RECORDING || g_state == AppState::FINALIZING ||
                g_state == AppState::TRANSLATING) {
                cancelActiveDictation();
            } else if (g_state == AppState::RETRY_CONFIRM ||
                       g_state == AppState::BLE_PENDING_CONFIRM) {
                if (g_state == AppState::BLE_PENDING_CONFIRM) {
                    g_hasPendingBleText = false;
                    g_pendingBleText.clear();
                }
                setState(AppState::IDLE);
                renderUi(true);
            }
            break;

        case ControlAction::MODE_ENGLISH:
            if (g_state == AppState::IDLE || g_state == AppState::COMPLETED) {
                g_cfg.dictationMode = static_cast<uint8_t>(DictationMode::ENGLISH_SMART);
                if (!g_wsConnectTaskRunning) {
                    g_stt.configure(g_cfg, DictationMode::ENGLISH_SMART);
                }
                ConfigManager::save(g_cfg);
                setState(AppState::IDLE, "Mode: English SMART");
                renderUi(true);
            }
            break;

        case ControlAction::MODE_MANDARIN:
            if (g_state == AppState::IDLE || g_state == AppState::COMPLETED) {
                g_cfg.dictationMode = static_cast<uint8_t>(DictationMode::MANDARIN_TO_ENGLISH);
                if (!g_wsConnectTaskRunning) {
                    g_stt.configure(g_cfg, DictationMode::MANDARIN_TO_ENGLISH);
                }
                ConfigManager::save(g_cfg);
                setState(AppState::IDLE, "Mode: Mandarin -> EN");
                renderUi(true);
            }
            break;

        case ControlAction::TOGGLE_SETTINGS:
            if (g_state == AppState::SETTINGS) {
                closeSettingsUi();
            } else if ((g_state == AppState::IDLE || g_state == AppState::COMPLETED ||
                        g_state == AppState::ERROR) &&
                       !Translator::isBusy()) {
                waitForWsConnectTask(4000);
                if (g_wsConnectTaskRunning) {
                    // Never race an active worker task; enter Settings as soon as it finishes
                    g_settingsOpenPending = true;
                    setState(g_state, "Waiting for API connect...");
                    renderUi(true);
                } else {
                    openSettingsUiNow();
                }
            }
            break;

        case ControlAction::RETRY_LAST:
            if ((g_state == AppState::IDLE || g_state == AppState::COMPLETED) &&
                !g_lastCompletedText.empty()) {
                setState(AppState::RETRY_CONFIRM);
                renderUi(true);
            } else if (g_state == AppState::IDLE) {
                setState(AppState::IDLE, "No previous transcript");
                renderUi(true);
            }
            break;

        case ControlAction::OPEN_PAIRING:
            if (g_state == AppState::IDLE || g_state == AppState::COMPLETED ||
                g_state == AppState::ERROR) {
                BleHid::openPairingWindow(60000UL);
                setState(AppState::IDLE, "BLE pairing open (60s)");
                renderUi(true);
            }
            break;

        case ControlAction::CONFIRM:
            if (g_state == AppState::RETRY_CONFIRM && !g_lastCompletedText.empty()) {
                executeConfirmedType(g_lastCompletedText);
            } else if (g_state == AppState::BLE_PENDING_CONFIRM && !g_pendingBleText.empty()) {
                executeConfirmedType(g_pendingBleText);
            }
            break;

        default:
            break;
    }

    // Handle Push-to-Talk state transitions
    if (kev.pttJustPressed && (g_state == AppState::IDLE || g_state == AppState::COMPLETED ||
                               g_state == AppState::ERROR)) {
        beginDictationRecording();
    } else if (kev.pttJustReleased && g_state == AppState::RECORDING) {
        finishRecordingAndFinalize();
    }

    // State-specific active processing
    switch (g_state) {
        case AppState::IDLE:
        case AppState::COMPLETED:
        case AppState::CANCELLED: {
            if (!g_wsConnectTaskRunning) {
                g_stt.poll();

                // Background non-blocking pre-warm (fixes C5 & C6):
                // - Never runs while dimmed or after an explicit idle session timeout
                // - Never blocks physical typing
                uint32_t now = millis();
                if (!Hardware::isDisplayDimmed() &&
                    !Translator::isBusy() &&
                    WifiManager::isConnected() &&
                    ConfigManager::hasApiKey(g_cfg) &&
                    !g_stt.isReady() &&
                    !g_stt.wasIdleClosed() &&
                    g_stt.canAutoReconnect() &&
                    (now - g_lastPrewarmCheckMs >= 1500UL)) {
                    g_lastPrewarmCheckMs = now;
                    if (g_stt.state() != ApiConnState::ERROR_AUTH) {
                        startBackgroundWsConnect();
                    }
                }
                if (g_stt.needsRenewal() && g_stt.isReady()) {
                    g_stt.disconnect();
                }
            }

            if (g_state == AppState::COMPLETED && (millis() - g_stateEnteredMs >= 4000UL)) {
                setState(AppState::IDLE);
                renderUi(true);
            } else if (g_state == AppState::CANCELLED && (millis() - g_stateEnteredMs >= 1200UL)) {
                setState(AppState::IDLE);
                renderUi(true);
            }
            break;
        }

        case AppState::RECORDING: {
            if (!WifiManager::isConnected()) {
                AudioCapture::stop(false);
                if (!g_wsConnectTaskRunning) g_stt.disconnect();
                g_metrics.failedCycles++;
                setState(AppState::ERROR, "Wi-Fi lost during rec");
                renderUi(true);
                break;
            }

            if (!g_wsConnectTaskRunning) {
                g_stt.poll();

                if (!g_turnStartedOnApi) {
                    if (g_stt.isReady()) {
                        if (g_stt.beginTurn()) {
                            g_turnStartedOnApi = true;
                        } else {
                            AudioCapture::stop(false);
                            g_metrics.failedCycles++;
                            setState(AppState::ERROR, g_stt.lastError()[0] ? g_stt.lastError() : "Turn start failed");
                            renderUi(true);
                            break;
                        }
                    } else if (g_stt.state() == ApiConnState::ERROR_AUTH ||
                               g_stt.state() == ApiConnState::ERROR_RATE_LIMIT ||
                               g_stt.state() == ApiConnState::ERROR_NET) {
                        AudioCapture::stop(false);
                        g_metrics.failedCycles++;
                        setState(AppState::ERROR, g_stt.lastError()[0] ? g_stt.lastError() : "API connect failed");
                        renderUi(true);
                        break;
                    }
                }

                if (g_turnStartedOnApi) {
                    int sent = 0;
                    while (sent < 4 && AudioCapture::popChunk(g_pcmChunk, AudioCapture::CHUNK_SAMPLES)) {
                        if (!g_stt.sendAudio(g_pcmChunk, AudioCapture::CHUNK_SAMPLES)) {
                            AudioCapture::stop(false);
                            g_stt.disconnect();
                            g_metrics.failedCycles++;
                            setState(AppState::ERROR, "Audio stream failed");
                            renderUi(true);
                            break;
                        }
                        sent++;
                    }
                }

                if (g_stt.hasInterimUpdate()) {
                    g_interimText = g_stt.interimText();
                }
            }

            if (!g_audioOverrunNoted && AudioCapture::overrunCount() > 0) {
                g_audioOverrunNoted = true;
                Serial.printf("[REC] WARNING: Audio overruns=%u\n",
                              static_cast<unsigned>(AudioCapture::overrunCount()));
            }

            if (millis() - g_stateEnteredMs >= static_cast<uint32_t>(g_cfg.maxRecordSec) * 1000UL) {
                Serial.println("[REC] Max recording duration reached; finalizing.");
                finishRecordingAndFinalize();
            }
            break;
        }

        case AppState::FINALIZING: {
            if (!g_wsConnectTaskRunning) {
                g_stt.poll();
            }
            if (g_stt.hasInterimUpdate()) {
                g_interimText = g_stt.interimText();
            }

            // Accept final if isFinalReady() OR server closed cleanly after delivering post-end final (C4)
            bool closedWithFinal = (!g_stt.isConnected() && g_stt.hasPostEndFinal());
            if (g_stt.isFinalReady() || closedWithFinal) {
                g_metrics.finalizeLatencyMs = millis() - g_stateEnteredMs;
                std::string finalTxt = g_stt.finalText();
                deliverFinalText(finalTxt);
            } else if (!g_stt.isConnected() || (millis() - g_stateEnteredMs > 12000UL)) {
                g_metrics.failedCycles++;
                if (!g_wsConnectTaskRunning) g_stt.disconnect();
                setState(AppState::ERROR,
                         g_stt.lastError()[0] ? g_stt.lastError() : "Finalization timeout");
                renderUi(true);
            }
            break;
        }

        case AppState::TRANSLATING: {
            if (Translator::isFinished()) {
                std::string translated;
                char errBuf[96] = {0};
                uint32_t trMs = 0;
                bool ok = Translator::takeResult(translated, errBuf, sizeof(errBuf), trMs);
                if (!ok) {
                    g_metrics.failedCycles++;
                    setState(AppState::ERROR, errBuf[0] ? errBuf : "Translation failed");
                    renderUi(true);
                } else {
                    g_metrics.translateLatencyMs = trMs;
                    finalizeAndTypeNormalized(translated);
                }
            } else if (millis() - g_stateEnteredMs > 16000UL) {
                Translator::cancel();
                g_metrics.failedCycles++;
                setState(AppState::ERROR, "Translation timeout");
                renderUi(true);
            }
            break;
        }

        case AppState::ERROR: {
            if (millis() - g_stateEnteredMs >= 5000UL) {
                if (g_hasPendingBleText && BleHid::isConnected()) {
                    setState(AppState::BLE_PENDING_CONFIRM);
                } else {
                    setState(AppState::IDLE);
                }
                renderUi(true);
            }
            break;
        }

        default:
            break;
    }

    // Periodic battery refresh every 15s
    if (millis() - g_lastBatteryUpdateMs >= 15000UL) {
        g_lastBatteryUpdateMs = millis();
        g_cachedBatteryPct = Hardware::getBatteryPercent();
        BleHid::setBatteryLevel(static_cast<uint8_t>(g_cachedBatteryPct));
    }

    bool preventDim = (g_state != AppState::IDLE);
    Hardware::updatePowerManagement(g_cfg.displayTimeoutSec, g_cfg.displayBrightness, preventDim);

    if (!Hardware::isDisplayDimmed()) {
        renderUi(false);
    }

    delay(4);
}

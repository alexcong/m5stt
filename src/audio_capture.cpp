#include "audio_capture.h"

#include <Arduino.h>
#include <M5Cardputer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <math.h>
#include <string.h>

namespace AudioCapture {

namespace {

int16_t s_ring[RING_SLOTS][CHUNK_SAMPLES];
int16_t s_dmaBuf[2][CHUNK_SAMPLES];

volatile size_t s_head = 0;
volatile size_t s_tail = 0;
volatile bool s_running = false;
volatile bool s_taskAlive = false;
volatile int s_tailChunksLeft = 0;

volatile float s_rmsNorm = 0.0f;
volatile int16_t s_peak = 0;
volatile uint32_t s_clipSamples = 0;
volatile uint32_t s_lastClipMs = 0;
volatile uint32_t s_overruns = 0;
volatile uint32_t s_capturedChunks = 0;

TaskHandle_t s_taskHandle = nullptr;
portMUX_TYPE s_ringMux = portMUX_INITIALIZER_UNLOCKED;

void analyzeChunk(const int16_t* samples, size_t count) {
    uint64_t sumSq = 0;
    int32_t peak = 0;
    uint32_t clips = 0;
    for (size_t i = 0; i < count; ++i) {
        int32_t v = samples[i];
        int32_t a = (v < 0) ? -v : v;
        if (a > peak) peak = a;
        if (a >= 32000) clips++;
        sumSq += static_cast<uint64_t>(v) * static_cast<uint64_t>(v);
    }
    float rms = sqrtf(static_cast<float>(sumSq) / static_cast<float>(count));
    float norm = rms / 10000.0f;
    if (norm > 1.0f) norm = 1.0f;

    s_rmsNorm = norm;
    s_peak = static_cast<int16_t>(peak > 32767 ? 32767 : peak);
    if (clips > 0) {
        s_clipSamples += clips;
        s_lastClipMs = millis();
    }
}

void pushChunk(const int16_t* samples) {
    portENTER_CRITICAL(&s_ringMux);
    size_t nextHead = (s_head + 1) % RING_SLOTS;
    if (nextHead == s_tail) {
        s_overruns++;
        portEXIT_CRITICAL(&s_ringMux);
        return;
    }
    memcpy(s_ring[s_head], samples, CHUNK_SAMPLES * sizeof(int16_t));
    s_head = nextHead;
    s_capturedChunks++;
    portEXIT_CRITICAL(&s_ringMux);
}

void captureTask(void* arg) {
    (void)arg;
    s_taskAlive = true;

    size_t cur = 0;
    if (!M5Cardputer.Mic.record(s_dmaBuf[cur], CHUNK_SAMPLES, SAMPLE_RATE_HZ, false)) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    while (s_running || s_tailChunksLeft > 0) {
        size_t next = 1 - cur;
        bool queued = M5Cardputer.Mic.record(s_dmaBuf[next], CHUNK_SAMPLES, SAMPLE_RATE_HZ, false);
        if (!queued) {
            // Avoid spinning CPU0 IDLE watchdog if Mic.record fails (fixes M2)
            vTaskDelay(pdMS_TO_TICKS(10));
            if (!s_running && s_tailChunksLeft <= 0) break;
            continue;
        }

        // Wait until s_dmaBuf[cur] completes while s_dmaBuf[next] records
        uint32_t waitT0 = millis();
        while (M5Cardputer.Mic.isRecording() > 1 && (millis() - waitT0 < 200)) {
            if (!s_running && s_tailChunksLeft <= 0) break;
            vTaskDelay(pdMS_TO_TICKS(2));
        }

        if (!s_running && s_tailChunksLeft <= 0) break;

        analyzeChunk(s_dmaBuf[cur], CHUNK_SAMPLES);
        pushChunk(s_dmaBuf[cur]);
        cur = next;

        if (!s_running && s_tailChunksLeft > 0) {
            s_tailChunksLeft--;
        }
    }

    // Drain any in-flight DMA buffer cleanly
    uint32_t waitStart = millis();
    while (M5Cardputer.Mic.isRecording() && (millis() - waitStart < 150)) {
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    s_taskAlive = false;
    s_taskHandle = nullptr;
    vTaskDelete(nullptr);
}

}  // namespace

bool init() {
    M5Cardputer.Speaker.end();

    auto micCfg = M5Cardputer.Mic.config();
    micCfg.sample_rate = SAMPLE_RATE_HZ;
    micCfg.stereo = false;
    micCfg.over_sampling = 1;
    micCfg.dma_buf_count = 6;
    micCfg.dma_buf_len = 256;
    micCfg.task_priority = 4;
    micCfg.task_pinned_core = 0;
    micCfg.magnification = 16;
    M5Cardputer.Mic.config(micCfg);

    bool ok = M5Cardputer.Mic.begin();
    if (ok && M5.getBoard() == m5::board_t::board_M5CardputerADV) {
        // M5Unified initializes ES8311 REG14 (PGA gain) to 0x10 (0 dB).
        // Boost PGA to +12 dB (0x14) for clean speech pickup without clipping.
        M5.In_I2C.writeRegister8(0x18, 0x14, 0x14, 100000);
        Serial.println("[AUDIO] ES8311 MEMS mic initialized (16kHz 16-bit mono, PGA +12dB)");
    } else if (ok) {
        Serial.println("[AUDIO] Mic initialized (16kHz 16-bit mono)");
    } else {
        Serial.println("[AUDIO] ERROR: Mic.begin() failed!");
    }
    return ok;
}

void clearStats() {
    portENTER_CRITICAL(&s_ringMux);
    s_head = 0;
    s_tail = 0;
    s_overruns = 0;
    s_clipSamples = 0;
    s_capturedChunks = 0;
    portEXIT_CRITICAL(&s_ringMux);
    s_rmsNorm = 0.0f;
    s_peak = 0;
    s_lastClipMs = 0;
}

bool start() {
    if (s_running) return true;
    // Wait for any previous capture task to exit completely before spawning (fixes M3)
    uint32_t waitT0 = millis();
    while (s_taskAlive && (millis() - waitT0 < 500)) {
        delay(2);
    }
    if (s_taskAlive) {
        Serial.println("[AUDIO] ERROR: Previous capture task still exiting");
        return false;
    }

    if (!M5Cardputer.Mic.isEnabled()) {
        if (!init()) return false;
    }

    clearStats();
    s_tailChunksLeft = 0;
    s_running = true;

    BaseType_t rc = xTaskCreatePinnedToCore(
        captureTask, "audio_cap", 4096, nullptr, 3, &s_taskHandle, 0);
    if (rc != pdPASS) {
        s_running = false;
        Serial.println("[AUDIO] ERROR: Failed to create audio capture task!");
        return false;
    }
    return true;
}

void stop(bool captureTail) {
    if (!s_running && !s_taskAlive) return;
    s_tailChunksLeft = captureTail ? 3 : 0;  // 3 * 60ms = 180ms trailing speech tail (H7)
    s_running = false;
    uint32_t maxWait = captureTail ? 600UL : 350UL;
    uint32_t t0 = millis();
    while (s_taskAlive && (millis() - t0 < maxWait)) {
        delay(2);
    }
    s_rmsNorm = 0.0f;
}

bool isRunning() {
    return s_running || s_taskAlive;
}

bool popChunk(int16_t* outSamples, size_t maxSamples) {
    if (!outSamples || maxSamples < CHUNK_SAMPLES) return false;
    portENTER_CRITICAL(&s_ringMux);
    if (s_head == s_tail) {
        portEXIT_CRITICAL(&s_ringMux);
        return false;
    }
    memcpy(outSamples, s_ring[s_tail], CHUNK_SAMPLES * sizeof(int16_t));
    s_tail = (s_tail + 1) % RING_SLOTS;
    portEXIT_CRITICAL(&s_ringMux);
    return true;
}

size_t queuedChunks() {
    portENTER_CRITICAL(&s_ringMux);
    size_t q = (s_head + RING_SLOTS - s_tail) % RING_SLOTS;
    portEXIT_CRITICAL(&s_ringMux);
    return q;
}

float currentRmsNormalized() {
    return s_rmsNorm;
}

int16_t lastPeak() {
    return s_peak;
}

bool hadRecentClipping() {
    return (s_lastClipMs != 0) && (millis() - s_lastClipMs < 500UL);
}

uint32_t overrunCount() {
    return s_overruns;
}

uint32_t totalClippingSamples() {
    return s_clipSamples;
}

uint32_t capturedChunks() {
    return s_capturedChunks;
}

void runHardwareProbe(uint32_t durationMs, TelemetryMetrics& metrics) {
    Serial.printf("[AUDIO] Running %ums microphone probe...\n", static_cast<unsigned>(durationMs));
    if (!start()) {
        Serial.println("[AUDIO] Probe failed: mic could not start.");
        return;
    }

    int16_t sink[CHUNK_SAMPLES];
    uint32_t t0 = millis();
    int16_t maxPeak = 0;
    float sumRms = 0.0f;
    uint32_t chunks = 0;

    while (millis() - t0 < durationMs) {
        if (popChunk(sink, CHUNK_SAMPLES)) {
            chunks++;
            if (s_peak > maxPeak) maxPeak = s_peak;
            sumRms += s_rmsNorm;
        }
        delay(5);
    }

    uint32_t clips = totalClippingSamples();
    uint32_t ovr = overrunCount();
    stop(false);

    metrics.lastPeak = maxPeak;
    metrics.lastRms = (chunks > 0) ? (sumRms / chunks) : 0.0f;
    metrics.clippingSamples = clips;
    metrics.audioOverruns = ovr;

    Serial.printf("[AUDIO] Probe done: chunks=%u peak=%d avgRmsNorm=%.3f clips=%u overruns=%u\n",
                  static_cast<unsigned>(chunks),
                  static_cast<int>(maxPeak),
                  metrics.lastRms,
                  static_cast<unsigned>(clips),
                  static_cast<unsigned>(ovr));
}

}  // namespace AudioCapture

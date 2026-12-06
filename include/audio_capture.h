#pragma once

#include <stdint.h>
#include <stddef.h>
#include "app_types.h"

namespace AudioCapture {

static constexpr uint32_t SAMPLE_RATE_HZ = 16000;
static constexpr size_t CHUNK_SAMPLES = 960;  // 60 ms @ 16 kHz (target: 40-80 ms)
static constexpr size_t RING_SLOTS = 28;      // 28 * 60 ms = 1.68 s bounded ring buffer (53.7 KB)

bool init();
bool start();
// When captureTail is true, captures ~180ms of trailing speech before stopping (fixes H7).
void stop(bool captureTail = false);
bool isRunning();

bool popChunk(int16_t* outSamples, size_t maxSamples);
size_t queuedChunks();

float currentRmsNormalized();
int16_t lastPeak();
bool hadRecentClipping();
uint32_t overrunCount();
uint32_t totalClippingSamples();
uint32_t capturedChunks();
void clearStats();

void runHardwareProbe(uint32_t durationMs, TelemetryMetrics& metrics);

}  // namespace AudioCapture

#pragma once

#include <stdint.h>
#include "app_types.h"

namespace Hardware {

bool init();
void update();

bool isCardputerAdv();
const char* boardName();
uint32_t flashSizeBytes();
uint32_t psramSizeBytes();

int getBatteryPercent();
int getBatteryVoltageMv();

void setBrightness(uint8_t brightness);
void notifyUserActivity();
void updatePowerManagement(uint16_t timeoutSec, uint8_t activeBrightness, bool preventDim);
bool isDisplayDimmed();

// Throttled to 250ms unless force=true to avoid walking heap every 4ms loop
void updateHeapMetrics(TelemetryMetrics& metrics, bool force = false);
void printDiagnostics(const TelemetryMetrics& metrics);

}  // namespace Hardware

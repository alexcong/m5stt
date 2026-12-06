#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string>
#include "app_types.h"

namespace Translator {

// Non-blocking async translation task so Esc cancellation and keyboard scanning
// stay 100% responsive during Mode C Mandarin->English translation (fixes M7).
// Caller must close the WebSocket before starting so only one TLS context is active.
bool startAsync(const AppConfig& cfg, const std::string& sourceText);
bool isBusy();
bool isFinished();
void cancel();

// Consume finished result; returns true if translation succeeded and was not cancelled.
bool takeResult(std::string& outEnglish, char* errBuf, size_t errBufSize, uint32_t& latencyMs);

}  // namespace Translator

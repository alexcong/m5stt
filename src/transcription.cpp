#include "transcription.h"
#include "text_normalizer.h"

#include <Arduino.h>

void GeminiTranscriptionProvider::configure(const AppConfig& cfg, DictationMode mode) {
    client_.configure(cfg, mode);
}

bool GeminiTranscriptionProvider::ensureConnected(TelemetryMetrics& metrics, uint32_t timeoutMs) {
    if (client_.isReady() && !client_.needsRenewal()) {
        return true;
    }
    return client_.connectAndSetup(metrics, timeoutMs);
}

void GeminiTranscriptionProvider::disconnect() {
    client_.disconnect();
}

void GeminiTranscriptionProvider::poll() {
    client_.poll();
}

bool GeminiTranscriptionProvider::isReady() const {
    return client_.isReady();
}

bool GeminiTranscriptionProvider::isConnected() const {
    return client_.isConnected();
}

ApiConnState GeminiTranscriptionProvider::state() const {
    return client_.state();
}

const char* GeminiTranscriptionProvider::lastError() const {
    return client_.lastError();
}

bool GeminiTranscriptionProvider::beginTurn() {
    return client_.sendActivityStart();
}

bool GeminiTranscriptionProvider::sendAudio(const int16_t* samples, size_t count) {
    return client_.sendAudioChunk(samples, count);
}

bool GeminiTranscriptionProvider::endTurn() {
    return client_.sendActivityEnd();
}

bool GeminiTranscriptionProvider::hasInterimUpdate() {
    return client_.hasInterimUpdate();
}

const std::string& GeminiTranscriptionProvider::interimText() const {
    return client_.interimText();
}

bool GeminiTranscriptionProvider::isFinalReady() const {
    return client_.isFinalReady();
}

bool GeminiTranscriptionProvider::hasPostEndFinal() const {
    return client_.hasPostEndFinal();
}

const std::string& GeminiTranscriptionProvider::finalText() const {
    return client_.finalText();
}

void GeminiTranscriptionProvider::resetTurn() {
    client_.clearTurnBuffers();
}

bool GeminiTranscriptionProvider::canAutoReconnect() const {
    return client_.canAutoReconnect();
}

void GeminiTranscriptionProvider::resetBackoff() {
    client_.resetBackoff();
}

bool GeminiTranscriptionProvider::wasIdleClosed() const {
    return client_.wasIdleClosed();
}

void GeminiTranscriptionProvider::clearIdleClosed() {
    client_.clearIdleClosed();
}

bool GeminiTranscriptionProvider::needsRenewal() const {
    return client_.needsRenewal();
}

uint32_t TranscriptDeduplicator::nextTurnId() {
    return ++seq_;
}

void TranscriptDeduplicator::markCancelled(uint32_t turnId) {
    lastCancelledTurnId_ = turnId;
}

bool TranscriptDeduplicator::shouldAcceptAndCommit(uint32_t turnId, const std::string& normalizedText) {
    if (turnId == 0 || normalizedText.empty()) return false;
    if (turnId == lastCancelledTurnId_) return false;
    if (turnId == lastCommittedTurnId_) return false;

    uint64_t h = TextNormalizer::hashText(normalizedText);
    uint32_t now = millis();
    // Cross-turn guard against rapid accidental double-commit within 1.5s (fixes M9)
    if (lastCommittedMs_ != 0 && h == lastCommittedHash_ && (now - lastCommittedMs_ < 1500UL)) {
        return false;
    }

    lastCommittedTurnId_ = turnId;
    lastCommittedHash_ = h;
    lastCommittedMs_ = now;
    return true;
}

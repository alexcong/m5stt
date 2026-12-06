#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string>
#include "app_types.h"
#include "gemini_client.h"

class ITranscriptionProvider {
public:
    virtual ~ITranscriptionProvider() = default;
    virtual void configure(const AppConfig& cfg, DictationMode mode) = 0;
    virtual bool ensureConnected(TelemetryMetrics& metrics, uint32_t timeoutMs) = 0;
    virtual void disconnect() = 0;
    virtual void poll() = 0;
    virtual bool isReady() const = 0;
    virtual bool isConnected() const = 0;
    virtual ApiConnState state() const = 0;
    virtual const char* lastError() const = 0;
    virtual bool beginTurn() = 0;
    virtual bool sendAudio(const int16_t* samples, size_t count) = 0;
    virtual bool endTurn() = 0;
    virtual bool hasInterimUpdate() = 0;
    virtual const std::string& interimText() const = 0;
    virtual bool isFinalReady() const = 0;
    virtual bool hasPostEndFinal() const = 0;
    virtual const std::string& finalText() const = 0;
    virtual void resetTurn() = 0;
    virtual bool canAutoReconnect() const = 0;
    virtual void resetBackoff() = 0;
    virtual bool wasIdleClosed() const = 0;
    virtual void clearIdleClosed() = 0;
    virtual bool needsRenewal() const = 0;
};

class GeminiTranscriptionProvider final : public ITranscriptionProvider {
public:
    void configure(const AppConfig& cfg, DictationMode mode) override;
    bool ensureConnected(TelemetryMetrics& metrics, uint32_t timeoutMs) override;
    void disconnect() override;
    void poll() override;
    bool isReady() const override;
    bool isConnected() const override;
    ApiConnState state() const override;
    const char* lastError() const override;
    bool beginTurn() override;
    bool sendAudio(const int16_t* samples, size_t count) override;
    bool endTurn() override;
    bool hasInterimUpdate() override;
    const std::string& interimText() const override;
    bool isFinalReady() const override;
    bool hasPostEndFinal() const override;
    const std::string& finalText() const override;
    void resetTurn() override;
    bool canAutoReconnect() const override;
    void resetBackoff() override;
    bool wasIdleClosed() const override;
    void clearIdleClosed() override;
    bool needsRenewal() const override;

private:
    GeminiLiveClient client_;
};

// Tracks turn IDs and short-window text hashes to prevent duplicate HID insertion.
class TranscriptDeduplicator {
public:
    uint32_t nextTurnId();
    void markCancelled(uint32_t turnId);
    bool shouldAcceptAndCommit(uint32_t turnId, const std::string& normalizedText);

private:
    uint32_t seq_ = 0;
    uint32_t lastCommittedTurnId_ = 0;
    uint32_t lastCancelledTurnId_ = 0;
    uint64_t lastCommittedHash_ = 0;
    uint32_t lastCommittedMs_ = 0;
};

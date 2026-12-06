#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string>
#include "app_types.h"
#include "ws_client.h"

class GeminiLiveClient {
public:
    GeminiLiveClient();

    void configure(const AppConfig& cfg, DictationMode mode);

    // Connect + send setup + wait for setupComplete (blocking up to timeoutMs).
    // Safe to call from a background FreeRTOS connect task (exclusive ownership during connect).
    bool connectAndSetup(TelemetryMetrics& metrics, uint32_t timeoutMs = 8000);

    // Graceful close (always frees TLS context).
    void disconnect();

    // Non-blocking poll (handles incoming JSON, keepalives, idle timeout, GoAway).
    void poll();

    bool isReady() const { return apiState_ == ApiConnState::READY; }
    bool isStreaming() const { return apiState_ == ApiConnState::STREAMING; }
    bool isConnected() const { return ws_.isConnected(); }
    ApiConnState state() const { return apiState_; }
    const char* lastError() const { return lastError_; }

    // Manual VAD push-to-talk turn lifecycle
    bool sendActivityStart();
    bool sendAudioChunk(const int16_t* pcmSamples, size_t sampleCount);
    bool sendActivityEnd();

    // Results for the active turn
    bool hasInterimUpdate();
    const std::string& interimText() const { return interimText_; }

    bool isFinalReady() const;
    bool hasPostEndFinal() const { return activityEnded_ && finalReceived_; }
    const std::string& finalText() const { return finalText_; }

    void clearTurnBuffers();

    // Backoff & idle lifecycle helpers
    bool canAutoReconnect() const;
    void resetBackoff();
    bool wasIdleClosed() const { return idleClosed_; }
    void clearIdleClosed() { idleClosed_ = false; }
    bool needsRenewal() const { return goAwayReceived_; }

private:
    static void onWsText(const char* data, size_t len, void* ctx);
    static void onWsClose(uint16_t code, const char* reason, void* ctx);

    void handleServerMessage(const char* data, size_t len);
    void handleServerClose(uint16_t code, const char* reason);
    bool sendSetupMessage();
    void recordFailureBackoff();

    SecureWsClient ws_;
    const AppConfig* cfg_ = nullptr;
    DictationMode mode_ = DictationMode::ENGLISH_SMART;

    volatile ApiConnState apiState_ = ApiConnState::DISCONNECTED;
    volatile bool setupComplete_ = false;
    bool goAwayReceived_ = false;
    bool idleClosed_ = false;
    char lastError_[128] = {0};

    // Turn state
    bool turnActive_ = false;
    bool activityEnded_ = false;
    bool interimDirty_ = false;
    bool finalReceived_ = false;
    bool turnDoneSignal_ = false;
    uint32_t finalReceivedMs_ = 0;
    uint32_t turnDoneMs_ = 0;
    uint32_t lastTurnEndMs_ = 0;

    std::string interimText_;
    std::string finalText_;

    // Exponential backoff for reconnects
    uint32_t nextReconnectMs_ = 0;
    uint32_t backoffMs_ = 2000;

    // Preallocated TX buffer for audio chunks (60ms PCM=1920B -> 2560B base64 -> ~2650B JSON)
    char txBuf_[4096];
};

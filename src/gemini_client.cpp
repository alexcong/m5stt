#include "gemini_client.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <mbedtls/base64.h>
#include <string.h>

namespace {

const JsonDocument& serverMessageFilter() {
    static JsonDocument s_filter;
    static bool s_inited = false;
    if (!s_inited) {
        s_filter["setupComplete"] = true;
        s_filter["goAway"]["timeLeft"] = true;
        s_filter["error"]["message"] = true;
        s_filter["error"]["code"] = true;
        s_filter["serverContent"]["interimInputTranscription"]["text"] = true;
        s_filter["serverContent"]["inputTranscription"]["text"] = true;
        s_filter["serverContent"]["generationComplete"] = true;
        s_filter["serverContent"]["turnComplete"] = true;
        s_inited = true;
    }
    return s_filter;
}

}  // namespace

GeminiLiveClient::GeminiLiveClient() {
    ws_.setCallbacks(&GeminiLiveClient::onWsText, &GeminiLiveClient::onWsClose, this);
    txBuf_[0] = '\0';
}

void GeminiLiveClient::configure(const AppConfig& cfg, DictationMode mode) {
    bool modeChanged = (mode_ != mode);
    cfg_ = &cfg;
    mode_ = mode;
    if (modeChanged && ws_.isConnected()) {
        disconnect();
    }
}

void GeminiLiveClient::resetBackoff() {
    backoffMs_ = 2000;
    nextReconnectMs_ = millis();
}

void GeminiLiveClient::recordFailureBackoff() {
    nextReconnectMs_ = millis() + backoffMs_;
    backoffMs_ = (backoffMs_ < 30000UL) ? (backoffMs_ * 2UL) : 30000UL;
}

bool GeminiLiveClient::canAutoReconnect() const {
    return static_cast<int32_t>(millis() - nextReconnectMs_) >= 0;
}

void GeminiLiveClient::clearTurnBuffers() {
    interimText_.clear();
    finalText_.clear();
    interimDirty_ = false;
    finalReceived_ = false;
    turnDoneSignal_ = false;
    activityEnded_ = false;
    turnActive_ = false;
    finalReceivedMs_ = 0;
    turnDoneMs_ = 0;
}

bool GeminiLiveClient::connectAndSetup(TelemetryMetrics& metrics, uint32_t timeoutMs) {
    if (!cfg_ || cfg_->apiKey[0] == '\0') {
        apiState_ = ApiConnState::ERROR_AUTH;
        snprintf(lastError_, sizeof(lastError_), "API key not configured");
        return false;
    }

    disconnect();
    apiState_ = ApiConnState::CONNECTING;
    setupComplete_ = false;
    goAwayReceived_ = false;
    idleClosed_ = false;
    lastError_[0] = '\0';

    uint32_t t0 = millis();

    char fullUrl[896];
    char extraHeader[576];
    extraHeader[0] = '\0';

    AuthMode auth = static_cast<AuthMode>(cfg_->authMode);
    int urlLen = 0;
    int hdrLen = 0;

    if (auth == AuthMode::API_KEY_QUERY) {
        const char* sep = strchr(cfg_->wsEndpoint, '?') ? "&" : "?";
        urlLen = snprintf(fullUrl, sizeof(fullUrl), "%s%skey=%s", cfg_->wsEndpoint, sep, cfg_->apiKey);
    } else if (auth == AuthMode::API_KEY_HEADER) {
        urlLen = snprintf(fullUrl, sizeof(fullUrl), "%s", cfg_->wsEndpoint);
        hdrLen = snprintf(extraHeader, sizeof(extraHeader), "x-goog-api-key: %s", cfg_->apiKey);
    } else if (auth == AuthMode::EPHEMERAL_TOKEN) {
        urlLen = snprintf(fullUrl, sizeof(fullUrl), "%s", cfg_->wsEndpoint);
        hdrLen = snprintf(extraHeader, sizeof(extraHeader), "Authorization: Token %s", cfg_->apiKey);
    } else {
        urlLen = snprintf(fullUrl, sizeof(fullUrl), "%s", cfg_->wsEndpoint);
        hdrLen = snprintf(extraHeader, sizeof(extraHeader), "Authorization: Bearer %s", cfg_->apiKey);
    }

    if (urlLen <= 0 || static_cast<size_t>(urlLen) >= sizeof(fullUrl) ||
        hdrLen < 0 || static_cast<size_t>(hdrLen) >= sizeof(extraHeader)) {
        apiState_ = ApiConnState::ERROR_AUTH;
        snprintf(lastError_, sizeof(lastError_), "Endpoint/token too long");
        return false;
    }

    Serial.printf("[GEMINI] Connecting WSS (authMode=%u, model=%s)...\n",
                  static_cast<unsigned>(cfg_->authMode), cfg_->transcribeModel);

    if (!ws_.connect(fullUrl, extraHeader[0] ? extraHeader : nullptr, timeoutMs)) {
        int status = ws_.lastHttpStatus();
        if (status == 401 || status == 403) {
            apiState_ = ApiConnState::ERROR_AUTH;
            snprintf(lastError_, sizeof(lastError_), "Auth error (HTTP %d)", status);
        } else if (status == 429) {
            apiState_ = ApiConnState::ERROR_RATE_LIMIT;
            snprintf(lastError_, sizeof(lastError_), "Rate limited (HTTP 429)");
        } else {
            apiState_ = ApiConnState::ERROR_NET;
            snprintf(lastError_, sizeof(lastError_), "%s", ws_.lastError());
        }
        Serial.printf("[GEMINI] Connect failed: %s\n", lastError_);
        recordFailureBackoff();
        return false;
    }

    if (!sendSetupMessage()) {
        apiState_ = ApiConnState::ERROR_NET;
        snprintf(lastError_, sizeof(lastError_), "Failed to send setup");
        ws_.disconnect(1000);
        recordFailureBackoff();
        return false;
    }

    // Wait for setupComplete; bail immediately if an API error arrives
    uint32_t waitStart = millis();
    while (!setupComplete_ && ws_.isConnected() &&
           apiState_ == ApiConnState::CONNECTING &&
           (millis() - waitStart < timeoutMs)) {
        ws_.poll();
        delay(5);
    }

    if (!setupComplete_) {
        if (apiState_ == ApiConnState::CONNECTING) {
            apiState_ = ApiConnState::ERROR_NET;
        }
        if (lastError_[0] == '\0') {
            snprintf(lastError_, sizeof(lastError_), "Setup timeout");
        }
        ws_.disconnect(1000);
        Serial.printf("[GEMINI] Setup failed: %s\n", lastError_);
        recordFailureBackoff();
        return false;
    }

    metrics.wsConnectMs = millis() - t0;
    apiState_ = ApiConnState::READY;
    lastTurnEndMs_ = millis();
    resetBackoff();
    Serial.printf("[GEMINI] Session READY in %ums\n", static_cast<unsigned>(metrics.wsConnectMs));
    return true;
}

bool GeminiLiveClient::sendSetupMessage() {
    JsonDocument doc;
    JsonObject setup = doc["setup"].to<JsonObject>();

    char modelPath[160];
    if (strchr(cfg_->transcribeModel, '/') != nullptr) {
        snprintf(modelPath, sizeof(modelPath), "%s", cfg_->transcribeModel);
    } else {
        snprintf(modelPath, sizeof(modelPath), "models/%s", cfg_->transcribeModel);
    }
    setup["model"] = modelPath;

    JsonObject genCfg = setup["generationConfig"].to<JsonObject>();
    JsonArray modalities = genCfg["responseModalities"].to<JsonArray>();
    modalities.add("TEXT");

    // Disable automatic VAD for deterministic push-to-talk manual endpointing
    JsonObject rtCfg = setup["realtimeInputConfig"].to<JsonObject>();
    JsonObject aad = rtCfg["automaticActivityDetection"].to<JsonObject>();
    aad["disabled"] = true;

    // SMART mode transcription configuration
    JsonObject txCfg = setup["inputAudioTranscription"].to<JsonObject>();
    txCfg["mode"] = "SMART";

    JsonArray langs = txCfg["languageCodes"].to<JsonArray>();
    if (mode_ == DictationMode::MANDARIN_TO_ENGLISH) {
        langs.add("cmn-Hans-CN");
        langs.add("en-US");
    } else {
        langs.add("en-US");
    }

    if (cfg_->customVocab[0] != '\0') {
        JsonArray vocab = txCfg["customVocabulary"].to<JsonArray>();
        char copy[256];
        strncpy(copy, cfg_->customVocab, sizeof(copy) - 1);
        copy[sizeof(copy) - 1] = '\0';
        char* tok = strtok(copy, ",");
        int count = 0;
        while (tok && count < 40) {
            while (*tok == ' ' || *tok == '\t') tok++;
            size_t tlen = strlen(tok);
            while (tlen > 0 && (tok[tlen - 1] == ' ' || tok[tlen - 1] == '\t')) {
                tok[--tlen] = '\0';
            }
            if (tlen > 0) {
                vocab.add(tok);
                count++;
            }
            tok = strtok(nullptr, ",");
        }
    }

    size_t len = serializeJson(doc, txBuf_, sizeof(txBuf_));
    if (len == 0 || len >= sizeof(txBuf_)) {
        return false;
    }
    return ws_.sendText(txBuf_, len);
}

void GeminiLiveClient::disconnect() {
    // Always invoke ws_.disconnect so TLS memory is freed even after write failure (M6)
    ws_.disconnect(ws_.isConnected() ? 1000 : 0);
    setupComplete_ = false;
    goAwayReceived_ = false;
    turnActive_ = false;
    if (apiState_ == ApiConnState::READY ||
        apiState_ == ApiConnState::STREAMING ||
        apiState_ == ApiConnState::CONNECTING) {
        apiState_ = ApiConnState::DISCONNECTED;
    }
}

bool GeminiLiveClient::sendActivityStart() {
    if (!ws_.isConnected() || !setupComplete_) return false;
    clearTurnBuffers();
    static constexpr const char MSG[] = "{\"realtimeInput\":{\"activityStart\":{}}}";
    if (!ws_.sendText(MSG, sizeof(MSG) - 1)) {
        apiState_ = ApiConnState::ERROR_NET;
        snprintf(lastError_, sizeof(lastError_), "Failed to send activityStart");
        return false;
    }
    turnActive_ = true;
    apiState_ = ApiConnState::STREAMING;
    return true;
}

bool GeminiLiveClient::sendAudioChunk(const int16_t* pcmSamples, size_t sampleCount) {
    if (!ws_.isConnected() || !turnActive_ || !pcmSamples || sampleCount == 0) return false;

    static constexpr const char PREFIX[] = "{\"realtimeInput\":{\"audio\":{\"data\":\"";
    static constexpr const char SUFFIX[] = "\",\"mimeType\":\"audio/pcm;rate=16000\"}}}";
    constexpr size_t prefixLen = sizeof(PREFIX) - 1;
    constexpr size_t suffixLen = sizeof(SUFFIX) - 1;

    const size_t rawBytes = sampleCount * sizeof(int16_t);
    const size_t maxB64 = ((rawBytes + 2) / 3) * 4 + 4;
    if (prefixLen + maxB64 + suffixLen + 1 > sizeof(txBuf_)) {
        return false;
    }

    memcpy(txBuf_, PREFIX, prefixLen);
    size_t b64Len = 0;
    int rc = mbedtls_base64_encode(
        reinterpret_cast<unsigned char*>(txBuf_ + prefixLen),
        sizeof(txBuf_) - prefixLen - suffixLen - 1,
        &b64Len,
        reinterpret_cast<const unsigned char*>(pcmSamples),
        rawBytes);
    if (rc != 0) {
        return false;
    }

    memcpy(txBuf_ + prefixLen + b64Len, SUFFIX, suffixLen);
    const size_t totalLen = prefixLen + b64Len + suffixLen;
    txBuf_[totalLen] = '\0';

    if (!ws_.sendText(txBuf_, totalLen)) {
        apiState_ = ApiConnState::ERROR_NET;
        snprintf(lastError_, sizeof(lastError_), "Audio send failed");
        return false;
    }
    return true;
}

bool GeminiLiveClient::sendActivityEnd() {
    if (!ws_.isConnected()) return false;

    // Reset post-end final flags BEFORE sending activityEnd so any partial
    // inputTranscription that arrived mid-recording never causes premature finish (C3).
    finalReceived_ = false;
    turnDoneSignal_ = false;
    finalReceivedMs_ = 0;
    turnDoneMs_ = 0;

    static constexpr const char MSG[] = "{\"realtimeInput\":{\"activityEnd\":{}}}";
    if (!ws_.sendText(MSG, sizeof(MSG) - 1)) {
        apiState_ = ApiConnState::ERROR_NET;
        snprintf(lastError_, sizeof(lastError_), "Failed to send activityEnd");
        return false;
    }
    activityEnded_ = true;
    lastTurnEndMs_ = millis();
    return true;
}

bool GeminiLiveClient::hasInterimUpdate() {
    if (!interimDirty_) return false;
    interimDirty_ = false;
    return true;
}

bool GeminiLiveClient::isFinalReady() const {
    if (!activityEnded_) return false;
    // Best case: both post-end final transcript AND turn/generation complete arrived (C4)
    if (finalReceived_ && turnDoneSignal_) return true;
    // Fallback 1: post-end final transcript arrived without turnComplete -> wait 1.0s settle
    if (finalReceived_ && (millis() - finalReceivedMs_ >= 1000UL)) {
        return true;
    }
    // Fallback 2: turnComplete arrived before/without inputTranscription -> wait 800ms
    // so an out-of-order inputTranscription still has time to arrive before finishing empty
    if (turnDoneSignal_ && (millis() - turnDoneMs_ >= 800UL)) {
        return true;
    }
    return false;
}

void GeminiLiveClient::poll() {
    ws_.poll();

    // Idle session auto-close to conserve RAM, battery, and billing
    if (ws_.isConnected() && apiState_ == ApiConnState::READY && !turnActive_ && cfg_) {
        uint32_t idleLimitMs = static_cast<uint32_t>(cfg_->idleSessionTimeoutSec) * 1000UL;
        if (idleLimitMs > 0 && (millis() - lastTurnEndMs_ >= idleLimitMs)) {
            Serial.println("[GEMINI] Closing idle API session (inactivity timeout)");
            idleClosed_ = true;  // Prevent immediate auto-reconnect loop while idle (C6)
            disconnect();
        }
    }
}

void GeminiLiveClient::onWsText(const char* data, size_t len, void* ctx) {
    static_cast<GeminiLiveClient*>(ctx)->handleServerMessage(data, len);
}

void GeminiLiveClient::onWsClose(uint16_t code, const char* reason, void* ctx) {
    static_cast<GeminiLiveClient*>(ctx)->handleServerClose(code, reason);
}

void GeminiLiveClient::handleServerClose(uint16_t code, const char* reason) {
    Serial.printf("[GEMINI] WS closed code=%u reason='%s'\n",
                  static_cast<unsigned>(code), reason ? reason : "");
    setupComplete_ = false;
    turnActive_ = false;

    if (code == 1008 || (reason && strstr(reason, "API key"))) {
        apiState_ = ApiConnState::ERROR_AUTH;
        if (reason && reason[0] != '\0') {
            snprintf(lastError_, sizeof(lastError_), "1008: %s", reason);
        } else {
            snprintf(lastError_, sizeof(lastError_), "Auth/policy close (%u)", code);
        }
    } else if (code == 1000) {
        apiState_ = ApiConnState::DISCONNECTED;
    } else {
        apiState_ = ApiConnState::ERROR_NET;
        if (reason && reason[0] != '\0') {
            snprintf(lastError_, sizeof(lastError_), "%u: %s", code, reason);
        } else {
            snprintf(lastError_, sizeof(lastError_), "WS closed (%u)", code);
        }
    }
}

void GeminiLiveClient::handleServerMessage(const char* data, size_t len) {
    JsonDocument doc;
    DeserializationError err = deserializeJson(
        doc, data, len, DeserializationOption::Filter(serverMessageFilter()));
    if (err) {
        Serial.printf("[GEMINI] JSON parse error: %s\n", err.c_str());
        return;
    }

    if (!doc["setupComplete"].isNull()) {
        setupComplete_ = true;
        return;
    }

    if (!doc["goAway"].isNull()) {
        goAwayReceived_ = true;
        Serial.println("[GEMINI] Received GoAway notice; will renew session.");
        return;
    }

    if (!doc["error"].isNull()) {
        int code = doc["error"]["code"] | 0;
        const char* msg = doc["error"]["message"] | "API error";
        if (code == 401 || code == 403) {
            apiState_ = ApiConnState::ERROR_AUTH;
        } else if (code == 429) {
            apiState_ = ApiConnState::ERROR_RATE_LIMIT;
        } else {
            apiState_ = ApiConnState::ERROR_NET;
        }
        snprintf(lastError_, sizeof(lastError_), "%s", msg);
        Serial.printf("[GEMINI] API error %d: %s\n", code, msg);
        return;
    }

    JsonObject sc = doc["serverContent"];
    if (sc.isNull()) return;

    JsonObject interim = sc["interimInputTranscription"];
    if (!interim.isNull()) {
        const char* txt = interim["text"] | "";
        if (txt[0] != '\0') {
            interimText_.assign(txt);
            interimDirty_ = true;
        }
    }

    JsonObject finalObj = sc["inputTranscription"];
    if (!finalObj.isNull()) {
        const char* txt = finalObj["text"] | "";
        // In SMART mode, inputTranscription returns the cumulative cleaned transcript.
        finalText_.assign(txt);
        // Only mark finalReceived_ once activityEnd has been sent (fixes C3 premature finish)
        if (activityEnded_) {
            finalReceived_ = true;
            finalReceivedMs_ = millis();
        }
        if (cfg_ && cfg_->logTranscripts) {
            Serial.printf("[GEMINI] inputTranscription (ended=%d, %uB): %s\n",
                          activityEnded_ ? 1 : 0,
                          static_cast<unsigned>(finalText_.size()),
                          finalText_.c_str());
        } else {
            Serial.printf("[GEMINI] inputTranscription received (ended=%d, %uB)\n",
                          activityEnded_ ? 1 : 0,
                          static_cast<unsigned>(finalText_.size()));
        }
    }

    if ((sc["generationComplete"] | false) || (sc["turnComplete"] | false)) {
        if (activityEnded_ && !turnDoneSignal_) {
            turnDoneSignal_ = true;
            turnDoneMs_ = millis();
        }
    }
}

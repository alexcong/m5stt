#pragma once

#include <stdint.h>
#include <stddef.h>
#include <WiFiClientSecure.h>

class SecureWsClient {
public:
    using TextCallback = void (*)(const char* data, size_t len, void* userCtx);
    using CloseCallback = void (*)(uint16_t code, const char* reason, void* userCtx);

    static constexpr size_t RX_BUFFER_SIZE = 12288;
    static constexpr size_t CTRL_BUFFER_SIZE = 125;

    SecureWsClient();

    void setCallbacks(TextCallback onText, CloseCallback onClose, void* userCtx);

    // Connect to wss:// URL with optional extra header line (without trailing \r\n).
    bool connect(const char* wssUrl, const char* extraHeader = nullptr, uint32_t timeoutMs = 8000);

    // Always tears down TLS socket even if connected_ is already false (prevents TLS leak).
    void disconnect(uint16_t closeCode = 1000);
    bool isConnected() const { return connected_; }
    int lastHttpStatus() const { return lastHttpStatus_; }
    const char* lastError() const { return lastError_; }

    // Send a masked WebSocket text frame (zero heap allocation).
    bool sendText(const char* payload, size_t len);
    bool sendPing();

    // Non-blocking poll for incoming frames + keepalive ping.
    void poll();

    uint32_t lastActivityMs() const { return lastActivityMs_; }

private:
    enum class RxStage : uint8_t {
        HEADER_2 = 0,
        EXT_LEN_2,
        EXT_LEN_8,
        PAYLOAD
    };

    bool sendFrame(uint8_t opcode, const uint8_t* payload, size_t len);
    bool writeAll(const uint8_t* data, size_t len);
    void resetRxState();
    void handleCompletedFrame();

    WiFiClientSecure tls_;
    bool connected_ = false;
    int lastHttpStatus_ = 0;
    char lastError_[96] = {0};

    TextCallback onText_ = nullptr;
    CloseCallback onClose_ = nullptr;
    void* userCtx_ = nullptr;

    uint32_t lastActivityMs_ = 0;
    uint32_t lastPingMs_ = 0;
    bool awaitingPong_ = false;

    // Incremental frame parser state
    RxStage rxStage_ = RxStage::HEADER_2;
    uint8_t hdrBuf_[10] = {0};
    size_t hdrPos_ = 0;
    bool frameFin_ = true;
    uint8_t frameOpcode_ = 0;
    uint8_t fragOpcode_ = 0;
    bool frameIsControl_ = false;
    size_t framePayloadLen_ = 0;
    size_t framePayloadRead_ = 0;

    // Dedicated control-frame buffer (RFC 6455: control frames may interleave fragments!)
    uint8_t ctrlBuf_[CTRL_BUFFER_SIZE];
    size_t ctrlLen_ = 0;

    // Reassembled data message buffer
    char rxBuf_[RX_BUFFER_SIZE];
    size_t rxMsgLen_ = 0;
    bool rxOverflow_ = false;
};

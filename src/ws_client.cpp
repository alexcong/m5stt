#include "ws_client.h"
#include "google_certs.h"

#include <Arduino.h>
#include <esp_system.h>
#include <mbedtls/base64.h>
#include <string.h>

namespace {

bool parseWssUrl(const char* url,
                 char* host, size_t hostSize,
                 uint16_t& port,
                 char* path, size_t pathSize) {
    if (!url) return false;
    const char* p = url;
    if (strncmp(p, "wss://", 6) == 0) {
        p += 6;
        port = 443;
    } else if (strncmp(p, "https://", 8) == 0) {
        p += 8;
        port = 443;
    } else {
        return false;
    }

    const char* slash = strchr(p, '/');
    const char* hostEnd = slash ? slash : (p + strlen(p));
    const char* colon = nullptr;
    for (const char* q = p; q < hostEnd; ++q) {
        if (*q == ':') {
            colon = q;
            break;
        }
    }

    size_t hostLen = static_cast<size_t>((colon ? colon : hostEnd) - p);
    if (hostLen == 0 || hostLen >= hostSize) return false;
    memcpy(host, p, hostLen);
    host[hostLen] = '\0';

    if (colon) {
        int parsedPort = atoi(colon + 1);
        if (parsedPort <= 0 || parsedPort > 65535) return false;
        port = static_cast<uint16_t>(parsedPort);
    }

    if (slash) {
        size_t pathLen = strlen(slash);
        if (pathLen >= pathSize) return false;
        memcpy(path, slash, pathLen + 1);
    } else {
        if (pathSize < 2) return false;
        path[0] = '/';
        path[1] = '\0';
    }
    return true;
}

}  // namespace

SecureWsClient::SecureWsClient() {
    rxBuf_[0] = '\0';
}

void SecureWsClient::setCallbacks(TextCallback onText, CloseCallback onClose, void* userCtx) {
    onText_ = onText;
    onClose_ = onClose;
    userCtx_ = userCtx;
}

void SecureWsClient::resetRxState() {
    rxStage_ = RxStage::HEADER_2;
    hdrPos_ = 0;
    frameFin_ = true;
    frameOpcode_ = 0;
    frameIsControl_ = false;
    framePayloadLen_ = 0;
    framePayloadRead_ = 0;
    ctrlLen_ = 0;
}

bool SecureWsClient::connect(const char* wssUrl, const char* extraHeader, uint32_t timeoutMs) {
    disconnect(0);
    lastHttpStatus_ = 0;
    lastError_[0] = '\0';

    char host[128];
    char path[640];
    uint16_t port = 443;
    if (!parseWssUrl(wssUrl, host, sizeof(host), port, path, sizeof(path))) {
        snprintf(lastError_, sizeof(lastError_), "Invalid/oversize WSS URL");
        return false;
    }

    tls_.setCACert(GOOGLE_ROOT_CA_BUNDLE);
    uint32_t secTimeout = (timeoutMs / 1000UL) + 1;
    tls_.setTimeout(secTimeout);
    tls_.setHandshakeTimeout(secTimeout + 1);

    if (!tls_.connect(host, port)) {
        char tlsErr[64] = {0};
        tls_.lastError(tlsErr, sizeof(tlsErr));
        snprintf(lastError_, sizeof(lastError_), "TLS connect failed: %s", tlsErr);
        tls_.stop();
        return false;
    }

    // Generate 16 random bytes -> base64 Sec-WebSocket-Key
    uint8_t nonce[16];
    for (int i = 0; i < 4; ++i) {
        uint32_t r = esp_random();
        memcpy(nonce + i * 4, &r, 4);
    }
    unsigned char keyB64[32] = {0};
    size_t keyOutLen = 0;
    mbedtls_base64_encode(keyB64, sizeof(keyB64) - 1, &keyOutLen, nonce, sizeof(nonce));
    keyB64[keyOutLen] = '\0';

    // Send HTTP/1.1 WebSocket Upgrade request (sized for long OAuth/ephemeral tokens)
    char req[1280];
    int n = 0;
    if (extraHeader && extraHeader[0] != '\0') {
        n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Key: %s\r\n"
                     "Sec-WebSocket-Version: 13\r\n"
                     "%s\r\n"
                     "\r\n",
                     path, host, reinterpret_cast<const char*>(keyB64), extraHeader);
    } else {
        n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Key: %s\r\n"
                     "Sec-WebSocket-Version: 13\r\n"
                     "\r\n",
                     path, host, reinterpret_cast<const char*>(keyB64));
    }

    if (n <= 0 || static_cast<size_t>(n) >= sizeof(req)) {
        snprintf(lastError_, sizeof(lastError_), "Upgrade request too long");
        tls_.stop();
        return false;
    }

    if (!writeAll(reinterpret_cast<const uint8_t*>(req), static_cast<size_t>(n))) {
        snprintf(lastError_, sizeof(lastError_), "Failed writing WS upgrade");
        tls_.stop();
        return false;
    }

    // Read HTTP response headers cleanly (handles lines longer than buffer without early exit)
    uint32_t startMs = millis();
    char line[256];
    size_t linePos = 0;
    bool firstLine = true;
    bool upgraded = false;
    bool headersDone = false;

    while (!headersDone && (millis() - startMs < timeoutMs)) {
        if (!tls_.connected() && tls_.available() == 0) {
            snprintf(lastError_, sizeof(lastError_), "Server closed during WS handshake");
            tls_.stop();
            return false;
        }
        if (tls_.available() == 0) {
            delay(5);
            continue;
        }
        int c = tls_.read();
        if (c < 0) continue;
        if (c == '\r') continue;
        if (c == '\n') {
            line[linePos] = '\0';
            if (firstLine) {
                firstLine = false;
                const char* sp = strchr(line, ' ');
                if (sp) lastHttpStatus_ = atoi(sp + 1);
                if (lastHttpStatus_ == 101) {
                    upgraded = true;
                } else {
                    snprintf(lastError_, sizeof(lastError_), "WS HTTP %d", lastHttpStatus_);
                }
            } else if (linePos == 0) {
                headersDone = true;
            }
            linePos = 0;
        } else if (linePos + 1 < sizeof(line)) {
            line[linePos++] = static_cast<char>(c);
        }
    }

    if (!upgraded || !headersDone) {
        if (lastError_[0] == '\0') {
            snprintf(lastError_, sizeof(lastError_), "WS handshake timeout");
        }
        tls_.stop();
        return false;
    }

    connected_ = true;
    lastActivityMs_ = millis();
    lastPingMs_ = lastActivityMs_;
    awaitingPong_ = false;
    rxMsgLen_ = 0;
    fragOpcode_ = 0;
    rxOverflow_ = false;
    resetRxState();
    return true;
}

void SecureWsClient::disconnect(uint16_t closeCode) {
    if (connected_ && closeCode != 0 && tls_.connected()) {
        uint8_t closePayload[2];
        closePayload[0] = static_cast<uint8_t>((closeCode >> 8) & 0xFF);
        closePayload[1] = static_cast<uint8_t>(closeCode & 0xFF);
        sendFrame(0x08, closePayload, 2);
    }
    connected_ = false;
    awaitingPong_ = false;
    // Always stop TLS to free ~44 KB mbedTLS buffers (fixes M6 leak on send failures)
    tls_.stop();
    resetRxState();
    rxMsgLen_ = 0;
    fragOpcode_ = 0;
    rxOverflow_ = false;
}

bool SecureWsClient::writeAll(const uint8_t* data, size_t len) {
    size_t sent = 0;
    uint32_t startMs = millis();
    while (sent < len) {
        if (!tls_.connected()) return false;
        size_t w = tls_.write(data + sent, len - sent);
        if (w > 0) {
            sent += w;
        } else {
            if (millis() - startMs > 3000) return false;
            delay(2);
        }
    }
    return true;
}

bool SecureWsClient::sendFrame(uint8_t opcode, const uint8_t* payload, size_t len) {
    if (!connected_ || !tls_.connected()) {
        connected_ = false;
        tls_.stop();
        return false;
    }

    uint8_t header[14];
    size_t hdrLen = 0;
    header[hdrLen++] = 0x80 | (opcode & 0x0F);  // FIN=1

    if (len < 126) {
        header[hdrLen++] = 0x80 | static_cast<uint8_t>(len);
    } else if (len <= 0xFFFF) {
        header[hdrLen++] = 0x80 | 126;
        header[hdrLen++] = static_cast<uint8_t>((len >> 8) & 0xFF);
        header[hdrLen++] = static_cast<uint8_t>(len & 0xFF);
    } else {
        header[hdrLen++] = 0x80 | 127;
        for (int i = 7; i >= 0; --i) {
            header[hdrLen++] = (i < 4) ? static_cast<uint8_t>((len >> (i * 8)) & 0xFF) : 0;
        }
    }

    uint8_t maskKey[4];
    uint32_t r = esp_random();
    memcpy(maskKey, &r, 4);
    memcpy(header + hdrLen, maskKey, 4);
    hdrLen += 4;

    if (!writeAll(header, hdrLen)) {
        connected_ = false;
        tls_.stop();
        return false;
    }

    // Mask and send payload in small stack chunks (zero heap allocation)
    uint8_t chunk[512];
    size_t offset = 0;
    while (offset < len) {
        size_t n = len - offset;
        if (n > sizeof(chunk)) n = sizeof(chunk);
        for (size_t i = 0; i < n; ++i) {
            chunk[i] = payload[offset + i] ^ maskKey[(offset + i) & 3];
        }
        if (!writeAll(chunk, n)) {
            connected_ = false;
            tls_.stop();
            return false;
        }
        offset += n;
    }

    lastActivityMs_ = millis();
    return true;
}

bool SecureWsClient::sendText(const char* payload, size_t len) {
    return sendFrame(0x01, reinterpret_cast<const uint8_t*>(payload), len);
}

bool SecureWsClient::sendPing() {
    lastPingMs_ = millis();
    awaitingPong_ = true;
    return sendFrame(0x09, nullptr, 0);
}

void SecureWsClient::handleCompletedFrame() {
    // Control frames use dedicated ctrlBuf_ so they NEVER corrupt fragmented data in rxBuf_ (H1)
    if (frameIsControl_) {
        if (frameOpcode_ == 0x08) {
            uint16_t code = 1005;
            char reason[128] = {0};
            if (ctrlLen_ >= 2) {
                code = (static_cast<uint16_t>(ctrlBuf_[0]) << 8) | ctrlBuf_[1];
                size_t rlen = ctrlLen_ - 2;
                if (rlen >= sizeof(reason)) rlen = sizeof(reason) - 1;
                memcpy(reason, ctrlBuf_ + 2, rlen);
                reason[rlen] = '\0';
            }
            // RFC 6455: echo Close frame before closing transport
            if (connected_ && tls_.connected()) {
                uint8_t echoPayload[2] = {
                    static_cast<uint8_t>((code >> 8) & 0xFF),
                    static_cast<uint8_t>(code & 0xFF)
                };
                sendFrame(0x08, echoPayload, 2);
            }
            connected_ = false;
            tls_.stop();
            rxMsgLen_ = 0;
            fragOpcode_ = 0;
            rxOverflow_ = false;
            if (onClose_) {
                onClose_(code, reason, userCtx_);
            }
            return;
        }

        if (frameOpcode_ == 0x09) {
            // PING -> reply PONG with exact control payload (<=125 bytes)
            sendFrame(0x0A, ctrlBuf_, ctrlLen_);
            return;
        }

        if (frameOpcode_ == 0x0A) {
            awaitingPong_ = false;
            return;
        }
        return;
    }

    uint8_t effectiveOpcode = (frameOpcode_ == 0x00) ? fragOpcode_ : frameOpcode_;
    if (frameOpcode_ == 0x01 || frameOpcode_ == 0x02) {
        fragOpcode_ = frameOpcode_;
    }

    if (frameFin_) {
        if (rxOverflow_) {
            Serial.println("[WS] ERROR: Incoming message exceeded 12KB RX buffer");
            disconnect(1009);
            if (onClose_) {
                onClose_(1009, "Message too large", userCtx_);
            }
            return;
        }
        if (effectiveOpcode == 0x01 || effectiveOpcode == 0x02) {
            rxBuf_[rxMsgLen_] = '\0';
            if (onText_) {
                onText_(rxBuf_, rxMsgLen_, userCtx_);
            }
        }
        rxMsgLen_ = 0;
        fragOpcode_ = 0;
        rxOverflow_ = false;
    }
}

void SecureWsClient::poll() {
    if (!connected_) return;

    if (!tls_.connected() && tls_.available() == 0) {
        connected_ = false;
        tls_.stop();
        if (onClose_) {
            onClose_(1006, "TCP closed", userCtx_);
        }
        return;
    }

    // Periodic WebSocket keepalive ping + pong timeout detection
    uint32_t now = millis();
    if (awaitingPong_ && (now - lastPingMs_ >= 10000UL)) {
        Serial.println("[WS] Keepalive PONG timeout; closing socket");
        disconnect(1006);
        if (onClose_) {
            onClose_(1006, "Pong timeout", userCtx_);
        }
        return;
    }
    if (!awaitingPong_ && (now - lastPingMs_ >= 20000UL) && (now - lastActivityMs_ >= 15000UL)) {
        sendPing();
    }

    int guard = 0;
    while (connected_ && tls_.available() > 0 && guard < 16) {
        guard++;
        lastActivityMs_ = millis();

        if (rxStage_ == RxStage::HEADER_2) {
            while (hdrPos_ < 2 && tls_.available() > 0) {
                int b = tls_.read();
                if (b < 0) break;
                hdrBuf_[hdrPos_++] = static_cast<uint8_t>(b);
            }
            if (hdrPos_ < 2) break;

            frameFin_ = (hdrBuf_[0] & 0x80) != 0;
            frameOpcode_ = hdrBuf_[0] & 0x0F;
            bool frameMasked = (hdrBuf_[1] & 0x80) != 0;
            uint8_t len7 = hdrBuf_[1] & 0x7F;
            frameIsControl_ = (frameOpcode_ >= 0x08);
            framePayloadRead_ = 0;
            ctrlLen_ = 0;
            hdrPos_ = 0;

            // RFC 6455: server->client frames MUST NOT be masked; control frames MUST have FIN=1 & len<=125
            if (frameMasked || (frameIsControl_ && (!frameFin_ || len7 > 125))) {
                disconnect(1002);
                if (onClose_) {
                    onClose_(1002, "Protocol error", userCtx_);
                }
                return;
            }

            if (len7 < 126) {
                framePayloadLen_ = len7;
                rxStage_ = RxStage::PAYLOAD;
            } else if (len7 == 126) {
                rxStage_ = RxStage::EXT_LEN_2;
            } else {
                rxStage_ = RxStage::EXT_LEN_8;
            }

            if (rxStage_ == RxStage::PAYLOAD && framePayloadLen_ == 0) {
                handleCompletedFrame();
                resetRxState();
            }
        } else if (rxStage_ == RxStage::EXT_LEN_2) {
            while (hdrPos_ < 2 && tls_.available() > 0) {
                int b = tls_.read();
                if (b < 0) break;
                hdrBuf_[hdrPos_++] = static_cast<uint8_t>(b);
            }
            if (hdrPos_ < 2) break;
            framePayloadLen_ = (static_cast<size_t>(hdrBuf_[0]) << 8) | hdrBuf_[1];
            hdrPos_ = 0;
            rxStage_ = RxStage::PAYLOAD;
        } else if (rxStage_ == RxStage::EXT_LEN_8) {
            while (hdrPos_ < 8 && tls_.available() > 0) {
                int b = tls_.read();
                if (b < 0) break;
                hdrBuf_[hdrPos_++] = static_cast<uint8_t>(b);
            }
            if (hdrPos_ < 8) break;
            uint64_t len64 = 0;
            for (int i = 0; i < 8; ++i) {
                len64 = (len64 << 8) | hdrBuf_[i];
            }
            framePayloadLen_ = (len64 > 0x100000ULL) ? 0x100000U : static_cast<size_t>(len64);
            hdrPos_ = 0;
            rxStage_ = RxStage::PAYLOAD;
        } else if (rxStage_ == RxStage::PAYLOAD) {
            size_t remaining = framePayloadLen_ - framePayloadRead_;
            int avail = tls_.available();
            if (avail <= 0) break;
            size_t toRead = static_cast<size_t>(avail);
            if (toRead > remaining) toRead = remaining;

            uint8_t tmp[256];
            if (toRead > sizeof(tmp)) toRead = sizeof(tmp);
            int got = tls_.read(tmp, toRead);
            if (got <= 0) break;

            if (frameIsControl_) {
                for (int i = 0; i < got; ++i) {
                    if (ctrlLen_ < CTRL_BUFFER_SIZE) {
                        ctrlBuf_[ctrlLen_++] = tmp[i];
                    }
                }
            } else {
                for (int i = 0; i < got; ++i) {
                    if (!rxOverflow_) {
                        if (rxMsgLen_ + 1 < RX_BUFFER_SIZE) {
                            rxBuf_[rxMsgLen_++] = static_cast<char>(tmp[i]);
                        } else {
                            rxOverflow_ = true;
                        }
                    }
                }
            }
            framePayloadRead_ += static_cast<size_t>(got);

            if (framePayloadRead_ >= framePayloadLen_) {
                handleCompletedFrame();
                resetRxState();
            }
        }
    }
}

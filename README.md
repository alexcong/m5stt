# M5Stack Cardputer ADV — Standalone AI Dictation Bluetooth Keyboard

Standalone ESP32-S3 firmware that turns the **M5Stack Cardputer ADV** into a portable Bluetooth LE HID keyboard with direct cloud AI voice dictation powered by **Google Gemini Transcribe Live 1** (`gemini-transcribe-live-1`, `SMART` mode) and Mandarin-to-English translation — requiring **no companion software or local server** during normal operation.

---

## Features

- **Mode A — Standard Bluetooth HID Keyboard (Default):**
  - Full US ANSI HID keyboard using **NimBLE-Arduino** with Secure Connections bonding and automatic host reconnection.
  - Supports Shift, Ctrl, Alt, Opt (GUI/Windows/Cmd), Esc (`Fn+\``), F1–F12 (`Fn+1..=`), Delete (`Fn+Backspace`), and arrow keys (`Fn+; . , /`).
  - Works seamlessly even when Wi-Fi or the Gemini API is unavailable.
- **Mode B — English AI Dictation (`EN-SMART`):**
  - Streams 16 kHz, 16-bit signed mono PCM audio in 60 ms chunks directly from the Cardputer ADV's **ES8311 + MEMS microphone** over TLS WebSockets (`wss://`) to **`gemini-transcribe-live-1`** (the real-time Live API counterpart to batch `gemini-transcribe-1`).
  - Uses **`SMART` mode** with **manual VAD** (`automaticActivityDetection.disabled = true`, explicit `activityStart` / `activityEnd`) to strip filler words ("um", "uh"), repetitions, false starts, and resolve spoken self-corrections while preserving technical terms (`CUDA`, `Python`, `MATLAB`, `ESP32-S3`, etc.) via configurable `customVocabulary`.
  - Uses a fresh pre-warmed session per utterance so `SMART` mode's stateful voice-editing never duplicates or rewrites previously typed text.
- **Mode C — Mandarin-to-English Translation (`ZH->EN`):**
  - Captures Mandarin Chinese or mixed Mandarin/English speech using `gemini-transcribe-live-1` (`SMART` mode, `languageCodes: ["cmn-Hans-CN", "en-US"]`), closes the WebSocket to free TLS SRAM, and translates to clean, natural English via a configurable lightweight Gemini REST model (default: `gemini-3.5-flash-lite`) before typing over BLE HID.
  - Note: `gemini-4-live-translate` was evaluated and requires `responseModalities: ["AUDIO"]`, streaming large 24 kHz base64 PCM audio responses unsuitable for a no-PSRAM ESP32-S3 text-only keyboard; the two-stage pipeline avoids audio bloat while delivering high-accuracy mixed Mandarin/English technical translation.
- **Transcript Safety & Normalization:**
  - Never types interim partials (`interimInputTranscription`) into the host computer.
  - Normalizes curly quotes, em/en dashes, Unicode ellipses, non-breaking spaces, and full-width punctuation to US ANSI ASCII.
  - Deduplicates finalized turns and suppresses output on cancellation (`Esc`).
  - Never auto-presses Enter after dictation.
  - If Bluetooth disconnects mid-dictation, retains finalized text and requires explicit user confirmation (`Enter`) after reconnection.

---

## Hardware Target: M5Stack Cardputer ADV

Designed specifically for the **Cardputer ADV (K132-Adv)**, not the original Cardputer:

| Subsystem | Cardputer ADV Hardware | Driver / Configuration |
| :--- | :--- | :--- |
| MCU | Stamp-S3A (`ESP32-S3FN8`, 240 MHz, 8 MB QIO flash, 0 PSRAM) | `espressif32@6.9.0`, Arduino framework |
| Keyboard | 56-key matrix via **TCA8418RTWR** (Internal I2C `SDA=8`, `SCL=9`, `INT=11`) | `M5Cardputer` (`TCA8418KeyboardReader`) |
| Audio | **ES8311** codec + MEMS mic (`BCK=41`, `WS=43`, `DIN=46`), speaker disabled during mic use | `M5Unified` `Mic_Class` + ES8311 PGA `+12 dB` (`REG14=0x14`) |
| Push-to-Talk | Dedicated **G0** button (`GPIO 0`, independent of keyboard matrix) | `M5Cardputer.BtnA` (configurable to `Fn+Space`) |
| Display | 1.14" ST7789V2 LCD, 240 × 135 | `M5GFX` direct drawing (0-byte full-screen sprite overhead) |
| Battery | 1500 mAh LiPo (`ADC=GPIO 10`) | `M5Cardputer.Power.getBatteryLevel()` + BLE Battery Service |

---

## Controls

| Control | Action |
| :--- | :--- |
| **Hold `Fn + Space`** or **`G0`** | Push-to-Talk: start recording and streaming (once started via `Fn + Space`, you can release `Fn` and hold `Space` alone) |
| **Release `Space` / `G0`** | Capture 180 ms trailing speech tail, finalize transcription (and translate in `ZH->EN`), and type via BLE HID |
| **`Fn + \`` (`Esc`)** | Cancel active recording, pending transcription, translation, typing, or go back / close Settings |
| **`Fn + D`** | Select **English SMART dictation** (`EN-SMART`) |
| **`Fn + T`** | Select **Mandarin-to-English translation** (`ZH->EN`) |
| **`Fn + S`** | Open / close the **on-device Settings UI** on the built-in display |
| **`Fn + R`** | Retry the most recent completed transcription (**requires `Enter` confirmation**) |
| **`Fn + P`** | Open a **60-second BLE pairing window** for adding a new host (once bonded, unbonded peers are rejected outside this window) |
| **`Enter`** | Confirm typing when prompted (Retry / BLE reconnected held text) |

---

## Build & Flash Instructions

### Prerequisites
- PlatformIO Core (`pio`) and Python 3.11+
- USB-C data cable connected to the Cardputer ADV (enumerates as native ESP32-S3 USB-Serial/JTAG, e.g., `COM4` on Windows, `/dev/ttyACM0` on Linux, `/dev/cu.usbmodem*` on macOS)

### Compile
```bash
pio run -e m5stack-cardputer-adv
```
Compiled binaries are output to `.pio/build/m5stack-cardputer-adv/`:
- `bootloader.bin` (`0x0000`)
- `partitions.bin` (`0x8000`)
- `firmware.bin` (`0x10000`)

### Flash (PlatformIO)
```bash
pio run -e m5stack-cardputer-adv -t upload --upload-port COM4
```
*(Do not perform a full flash erase; PlatformIO writes only bootloader, partitions, otadata, and app0.)*

### Flash (esptool)
```bash
esptool --chip esp32s3 --port COM4 --baud 1500000 write-flash \
  0x0000 .pio/build/m5stack-cardputer-adv/bootloader.bin \
  0x8000 .pio/build/m5stack-cardputer-adv/partitions.bin \
  0x10000 .pio/build/m5stack-cardputer-adv/firmware.bin
```

### Manual Bootloader Entry (if auto-reset does not trigger)
1. Slide the side power switch on the Cardputer ADV to **OFF**.
2. Press and hold the **G0** button.
3. Plug the USB-C data cable into the computer while holding **G0**.
4. Release **G0** after ~1 second — the ESP32-S3 is now in ROM download mode.

---

## Initial Setup & API Configuration

### Option 1: Built-in Display Settings UI (Standalone, No PC or Wi-Fi Server Needed)
1. Press **`Fn + S`** on the Cardputer ADV to open the on-device Settings menu on the 240 × 135 LCD.
2. Navigate menus with **`;` / `.`** (or `Fn+;` / `Fn+.`), adjust values with **`,` / `/`** (or `Fn+,` / `Fn+/`), press **`Enter`** to select or edit, and **`Backspace` / `Esc`** (`Fn+\``) to go back.
3. Configure everything directly on the device:
   - **Wi-Fi Networks** (up to **3 slots**):
     - **Scan & Connect**: Scans nearby 2.4 GHz networks with RSSI and security badges (`OPEN`, `WPA`, `ENT`), automatically prompting for password (WPA/WPA2-PSK) or username + password (WPA2-Enterprise EAP/TTLS-MSCHAPv2). If all 3 slots are occupied, prompts which slot to replace.
     - **Manual Slot Editor**: Configure SSID (including hidden networks), Auth type (`Password/Open`, `User+Pass (EAP)`, `User+Pass TTLS-MSv2`), Username, Password, Connect Now, or Clear Slot.
   - **API & Models**:
     - **Google API Key / OAuth or Ephemeral Token** (masked by default; press `Tab` in the text editor to show/hide, `Ctrl+U` or `Fn+C` to clear).
     - **Auth Mode**: `0` Developer API Key (`?key=`), `1` Header (`x-goog-api-key`), `2` Google Cloud OAuth (`Bearer`), `3` Gemini Ephemeral Token (`Token`).
     - **Transcribe Model** (`gemini-transcribe-live-1`), **Translate Model** (`gemini-3.5-flash-lite`), **Custom Vocabulary**, **WebSocket Endpoint** & **REST Endpoint** (restricted to `*.googleapis.com`; changing endpoints clears the saved API key so you re-enter it).
   - **Dictation**: Mode (`EN-SMART` / `ZH->EN`), PTT Trigger, Typing Delay (4–80 ms), Transcript Newlines (`Space` / `Shift+Enter` / `Enter`), Max Recording Duration, Idle API Session Timeout.
   - **Display & System**: Live Display Brightness, Screen Dim Timeout, Serial Transcript Logging, BLE Pairing (60s window), Device Info, Reset Defaults, Reboot.
4. Changes save immediately to NVS. Press **`Fn + S`** (or `Esc` from the root menu) to return to normal keyboard & dictation mode.

### Option 2: USB Serial CLI (`115200` baud)
Connect a serial monitor at `115200` baud and type `help`:
```text
set wifi 0 MyNetworkSSID MyPassword
set wifi-ent 1 peap CorpWifiSSID myuser mypassword
set key YOUR_GEMINI_API_KEY
set auth 0
diag
mictest 2000
connect
```
Credentials are never echoed back or printed in logs.

### Bluetooth Pairing
1. On Windows/macOS/Linux, open Bluetooth settings and add device **`Cardputer ADV AI`**.
2. Pair via Just Works (no PIN required). Bonding is persisted in NVS so the keyboard reconnects automatically.

---

## Security & Credential Storage Notes

- **TLS Verification:** All WebSocket (`wss://`) and HTTPS connections validate server certificates against the verified **Google Trust Services Root CA bundle (`GTS Root R1–R4`)** in [include/google_certs.h](include/google_certs.h) and restrict configured endpoints to `*.googleapis.com`. Certificate validation is never disabled. Note: because the device does not run NTP, certificate expiry dates are not checked (`MBEDTLS_HAVE_TIME_DATE` is off in Arduino-ESP32).
- **No Configuration Web Server / SoftAP:** All settings are edited locally on the Cardputer ADV's built-in display and keyboard (HID passthrough is strictly disabled while in Settings and until exit keys are released so passwords and API keys are never sent over Bluetooth; saved secrets are not prefilled into the text editor).
- **WPA2-Enterprise Note:** Enterprise Wi-Fi uses `"anonymous"` as the outer EAP identity to avoid broadcasting your username in cleartext, and connects without a pinned RADIUS server CA certificate (server certificate is not verified). Only connect to trusted corporate/campus networks.
- **BLE Bonding Protection:** Open pairing is permitted when no hosts are bonded; once bonded, unbonded peers are rejected unless you explicitly open a 60-second pairing window with `Fn + P` (or from Settings).
- **No Secret Leakage:** API keys, tokens, and Wi-Fi passwords are never committed to Git and never printed in serial logs. Transcript logging over Serial is disabled by default (`logTx=0`).
- **ESP32 NVS Limitation:** Configuration is stored in ESP32 NVS flash, which is **unencrypted at rest** unless hardware Flash Encryption / NVS Encryption eFuses are enabled (not modified by this firmware to preserve device recoverability). Do not embed long-lived Google Cloud service account private keys in firmware; prefer restricted API keys or short-lived OAuth / Gemini Ephemeral Tokens.

---

## Project Architecture

```text
platformio.ini
partitions.csv
include/
  app_types.h          State machine enums, AppConfig, TelemetryMetrics
  google_certs.h       Verified Google Trust Services Root CAs (GTS Root R1-R4)
  hardware.h           Cardputer ADV init, battery, backlight dimming, heap stats
  config_manager.h     NVS persistent settings & sanitized logging
  wifi_manager.h       Multi-SSID STA (PSK/Open/WPA2-Enterprise) w/ backoff & async scan
  settings_ui.h        Built-in 240x135 LCD settings menus, Wi-Fi scanner & text editor
  ble_hid.h            NimBLE-Arduino BLE HID keyboard (bonding, US ANSI, chunked typing)
  keyboard.h           TCA8418 keyboard scan, modifiers, Fn hotkeys, G0 PTT, UI key repeat
  audio_capture.h      ES8311 16kHz 16-bit mono PCM double-buffered capture & ring buffer
  ws_client.h          Zero-churn RFC 6455 WSS client over WiFiClientSecure
  gemini_client.h      Gemini Transcribe Live 1 SMART + manual VAD protocol
  transcription.h      Modular ITranscriptionProvider interface + TranscriptDeduplicator
  translation.h        Mode C Mandarin+English -> English REST translator
  text_normalizer.h    UTF-8 Unicode punctuation -> US ANSI ASCII normalizer
  display.h            Minimal 240x135 LCD interface
src/                   Matching .cpp implementations + main.cpp state machine
test/test_normalizer/  Unity unit tests for Unicode normalization
```

---

## Third-Party Dependencies & Licenses

| Library | Version | License | Purpose |
| :--- | :--- | :--- | :--- |
| [m5stack/M5Cardputer](https://github.com/m5stack/M5Cardputer) | 1.1.1 | MIT | Cardputer ADV TCA8418 keyboard & board wrapper |
| [m5stack/M5Unified](https://github.com/m5stack/M5Unified) | 0.3.1 | MIT | Cardputer ADV ES8311 codec, I2S mic, display, power |
| [m5stack/M5GFX](https://github.com/m5stack/M5GFX) | 0.3.1 | MIT | ST7789V2 240×135 LCD rendering |
| [h2zero/NimBLE-Arduino](https://github.com/h2zero/NimBLE-Arduino) | 2.6.0 | Apache-2.0 | Low-SRAM Bluetooth LE HID keyboard stack |
| [bblanchon/ArduinoJson](https://github.com/bblanchon/ArduinoJson) | 7.4.3 | MIT | Filtered low-RAM JSON parsing & serialization |
| [ThrowTheSwitch/Unity](https://github.com/ThrowTheSwitch/Unity) | 2.6.1 | MIT | Unit testing framework |

No code was copied from unlicensed or GPL-licensed reference repositories (`vibe-cardputer`, `ESP32-S3-Gemini-Live-Speech-to-Text`, `M5Gemini`). All application firmware is original clean-room C++.

---

## Known Limitations

- **US ANSI Keyboard Layout Only:** Default HID keycode mapping assumes a US ANSI layout on the host OS; non-US host keymaps may shift punctuation characters.
- **No Direct CJK Unicode HID Input:** Mode C translates Mandarin/mixed speech into English ASCII text.
- **Single Active TLS Context:** Due to no-PSRAM SRAM constraints, Mode C closes the WebSocket before opening the HTTPS REST request for translation (~400 ms extra overhead, guarantees stable heap headroom).
- **OAuth Token Refresh:** Google Cloud Bearer tokens can be provisioned via the built-in display Settings UI or Serial CLI (`authMode=2`); automatic server-side OAuth refresh requires an external token broker (no service account private key is embedded on-device).

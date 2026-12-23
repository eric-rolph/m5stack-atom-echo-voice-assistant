# M5Stack ATOM Echo Voice Assistant

Bare-metal ESP-IDF C firmware that connects an [M5Stack ATOM Echo](https://docs.m5stack.com/en/atom/atomecho) directly to the OpenAI Realtime API over TLS WebSockets, with no proxy or companion server.

## Hardware Constraints and Architecture

The ATOM Echo runs on an ESP32-PICO-D4 with 320 KB of internal SRAM and no external PSRAM, which shapes every part of the firmware:

- **Direct WSS connection**: Uses `esp_websocket_client` and `esp_crt_bundle` to connect straight to `wss://api.openai.com/v1/realtime?model=gpt-realtime-2.1-mini` without a Node.js, Edge Worker, or Home Assistant intermediary.
- **Pure ESP-IDF (C)**: Written directly against ESP-IDF drivers (`i2s_pdm`, `i2s_std`, FreeRTOS, mbedTLS) with no Arduino or ESPHome layer.
- **Static audio and WebSocket buffers**: Pre-allocates fixed buffers for WebSocket RX (`40 KB`), Base64 decoding (`30 KB`), speaker stereo conversion (`8 KB`), and mic capture (`2 KB`) so incoming `response.output_audio.delta` payloads decode and stream to I2S DMA without heap fragmentation or TLS out-of-memory failures.
- **Shared `GPIO33` multiplexing**: On the ATOM Echo, `GPIO33` serves as both the PDM microphone clock and the I2S speaker word-select. The firmware runs half-duplex, tearing down and reinitializing the I2S channel when switching between microphone capture and speaker playback.

## Capabilities

- Streams 24 kHz 16-bit PCM audio over TLS WebSockets to `gpt-realtime-2.1-mini`.
- Reassembles fragmented WebSocket frames and decodes Base64 audio chunks via mbedTLS.
- Converts mono 24 kHz audio to stereo for the NS4168 I2S amplifier using a 12-descriptor DMA ring (`512` frames per descriptor) to absorb network jitter.
- Automatically reconnects Wi-Fi and TLS WebSocket sessions on drop, and prompts an initial greeting on connect.

## Hardware Pinout

Configured for the **M5Stack ATOM Echo** (ESP32-PICO-D4, 240 MHz, 320 KB SRAM):

- **Microphone (SPM1423 PDM)**: CLK `GPIO33`, DATA `GPIO23`
- **Speaker (NS4168 I2S)**: BCK `GPIO19`, WS `GPIO33`, DATA `GPIO22`
- **Button**: `GPIO39`
- **RGB LED**: `GPIO27`

## Build and Flash

1. Configure your Wi-Fi SSID, password, and OpenAI API key via `idf.py menuconfig` (`main/Kconfig.projbuild`).
2. Build and flash using ESP-IDF v5.5+:

```bash
idf.py build flash monitor
```

3. On boot, the device joins Wi-Fi, opens a TLS WebSocket to the OpenAI Realtime API, and plays an initial greeting. Speak after playback finishes and the firmware switches `GPIO33` back to microphone mode.

## Host Unit Tests

```bash
gcc -std=c11 -Wall -Wextra -Werror -O2 tests/test_audio_utils.c -o test_audio_utils && ./test_audio_utils
```

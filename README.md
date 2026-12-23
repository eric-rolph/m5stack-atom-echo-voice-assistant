# M5Stack ATOM Echo Voice Assistant

Firmware that turns an [M5Stack ATOM Echo](https://docs.m5stack.com/en/atom/atomecho) into a small voice assistant. You talk, OpenAI answers through the built-in speaker, and there is no proxy or companion server to run.

> [!IMPORTANT]
> **This is not an offline assistant.** While it is connected, it streams microphone audio to the OpenAI Realtime API all the time, except while it is speaking. There is no wake word, push-to-talk or mute button. Unplug it to stop it.
>
> **Your Wi-Fi password and OpenAI API key are built into the firmware.** Use a separate key that you can revoke, and don't share the board or its `build` files.

## What you need

- An M5Stack ATOM Echo. The microphone and speaker are built in, so there is nothing to wire
- A USB-C data cable
- 2.4 GHz Wi-Fi with WPA2 or newer security
- An OpenAI API key with Realtime API access
- ESP-IDF v5.5 or later

## Build and flash

1. In an ESP-IDF terminal, open the settings from this folder:

   ```bash
   idf.py menuconfig
   ```

2. Under **M5Stack ATOM Echo Configuration**, set the Wi-Fi SSID, Wi-Fi password and OpenAI API key. Set **Local time zone** too, or the assistant answers in UTC. They are saved in `sdkconfig`, which Git ignores. Never commit that file.
3. Build, flash and watch the log:

   ```bash
   idf.py build flash monitor
   ```

When it starts, the device joins Wi-Fi, connects to OpenAI and says hello. Speak after it finishes. It can't hear you while it talks.

> [!NOTE]
> **If you flashed your device before 23 December 2026, build and flash it again.** The old firmware uses `gpt-realtime-mini`, which OpenAI plans to [shut down on 20 January 2027](https://developers.openai.com/api/docs/deprecations).
>
> The firmware now uses its replacement, `gpt-realtime-2.1-mini`, set in [`main/main.c`](main/main.c). It builds, but it hasn't been tried on a real device yet.

## If something goes wrong

| What the log says | What to do |
| --- | --- |
| `CONFIG_OPENAI_API_KEY is empty!` | Set the key in `menuconfig`, then build and flash again |
| `WiFi disconnected`, again and again | Check the SSID and password. It keeps trying, waiting up to 30 seconds between attempts |
| `WEBSOCKET_EVENT_ERROR` | Check that the key is valid and that your OpenAI account can use the model |
| Connected, but no reply | Wait for the greeting to finish before you speak |

## Pins

These connections are inside the ATOM Echo (ESP32-PICO-D4, 240 MHz, 320 KB SRAM).

| Part | Pins |
| --- | --- |
| **Microphone** (SPM1423 PDM) | CLK `GPIO33`, DATA `GPIO23` |
| **Speaker** (NS4168 I2S) | BCK `GPIO19`, WS `GPIO33`, DATA `GPIO22` |
| **Button** | `GPIO39`, not used by this firmware |
| **RGB LED** | `GPIO27`, not used by this firmware |

## How it works

The ATOM Echo has 320 KB of internal SRAM and no external PSRAM, which shapes every part of the firmware:

- **Direct connection:** it uses `esp_websocket_client` and `esp_crt_bundle` to connect straight to `wss://api.openai.com/v1/realtime`, with no Node.js, Edge Worker or Home Assistant in between.
- **Plain ESP-IDF in C:** it is written against the ESP-IDF drivers (`i2s_pdm`, `i2s_std`, FreeRTOS, mbedTLS), with no Arduino or ESPHome layer.
- **Shared `GPIO33`:** this pin is both the microphone clock and the speaker word-select. The firmware runs half-duplex, which means it listens or speaks but never both. It rebuilds the I2S channel at each switch.
- **Fixed buffers:** WebSocket receive (`40 KB`), Base64 decoding (`30 KB`), stereo conversion (`8 KB`) and microphone capture (`2 KB`) are set aside at build time. This avoids heap fragmentation and TLS out-of-memory failures.
- **Audio:** 24 kHz, 16-bit PCM both ways. Replies arrive as Base64 chunks (`response.output_audio.delta`), and mono becomes stereo for the NS4168 amplifier. A ring of 12 DMA descriptors with `512` frames each absorbs network jitter.
- **Date and time:** the board gets the time from `pool.ntp.org` and tells the model when a session opens and each time you start speaking.
- **Reconnecting:** it restores dropped Wi-Fi and WebSocket connections by itself, and greets you again each time it connects.

## Host unit tests

These check the audio and message helpers on a computer, without the device.

```bash
gcc -std=c11 -Wall -Wextra -Werror -O2 tests/test_audio_utils.c -o test_audio_utils && ./test_audio_utils
```

## License

MIT License. See [LICENSE](LICENSE).

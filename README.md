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

2. Under **M5Stack ATOM Echo Configuration**, set the Wi-Fi SSID, Wi-Fi password and OpenAI API key. Set **Local time zone** too, or the assistant answers in UTC. You can also change the **OpenAI model** and **OpenAI voice** here. They are saved in `sdkconfig`, which Git ignores. Never commit that file.
3. Build, flash and watch the log:

   ```bash
   idf.py build flash monitor
   ```

When it starts, the device joins Wi-Fi, connects to OpenAI and says hello once. Speak after it finishes. It can't hear you while it talks.

> [!NOTE]
> **If you flashed your device before 23 December 2026, build and flash it again.** The old firmware uses `gpt-realtime-mini`, which OpenAI plans to [shut down on 20 January 2027](https://developers.openai.com/api/docs/deprecations). It also goes silent after an hour, when OpenAI ends the session.
>
> **If you already have an `sdkconfig` file, delete it first** and enter your settings again. ESP-IDF only reads the new defaults in [`sdkconfig.defaults`](sdkconfig.defaults) when it creates that file.

## Model and cost

The default is `gpt-realtime-2.1`, OpenAI's best model for this kind of device. `gpt-realtime-2.1-mini` costs [about a third as much](https://developers.openai.com/api/docs/pricing) for speech, and you can switch to it in `menuconfig`.

The newer `gpt-live` models are built to listen while they speak, which the ATOM Echo can't do. They also charge for every minute they are connected, and this device stays connected all day.

## If something goes wrong

| What the log says | What to do |
| --- | --- |
| `CONFIG_OPENAI_API_KEY is empty!` | Set the key in `menuconfig`, then build and flash again |
| `WiFi disconnected`, again and again | Check the SSID and password. It keeps trying, waiting up to 30 seconds between attempts |
| `WEBSOCKET_EVENT_ERROR, HTTP status 401` | Check that the key is valid |
| `OpenAI reported an error` or `OpenAI could not reply` | The rest of the line gives OpenAI's reason, such as no credit or a model your account can't use |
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
- **Fixed buffers:** WebSocket receive (`40 KB`), Base64 decoding (`3 KB`), stereo conversion (`6 KB`), microphone capture (`2 KB`) and outgoing messages (`3 KB`) are set aside at build time. Replies are decoded and played in small pieces, which leaves more memory for the network.
- **Audio:** 24 kHz, 16-bit PCM both ways. Replies arrive as Base64 chunks (`response.output_audio.delta`), and mono becomes stereo for the NS4168 amplifier. The speaker keeps 256 ms of audio ready and the microphone can hold 512 ms, so short network stalls don't cut words out.
- **Date and time:** the board gets the time from `pool.ntp.org` and tells the model when a session opens and each time you start speaking.
- **Background noise:** OpenAI filters the microphone audio, and the model can choose not to answer when it hears a TV, noise or people talking to each other.
- **Reconnecting:** it restores dropped Wi-Fi and WebSocket connections by itself. OpenAI ends every session after 60 minutes, so once an hour the device reconnects and forgets the conversation so far.
- **Log:** after each reply it logs how long the first sound took, any gaps in the audio, lost microphone audio and free memory.

## Host unit tests

These check the audio and message helpers on a computer, without the device.

```bash
gcc -std=c11 -Wall -Wextra -Werror -O2 tests/test_audio_utils.c -o test_audio_utils && ./test_audio_utils
```

## License

MIT License. See [LICENSE](LICENSE).

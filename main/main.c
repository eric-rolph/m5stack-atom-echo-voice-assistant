#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif_sntp.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "driver/i2s_pdm.h"
#include "driver/i2s_std.h"
#include "esp_websocket_client.h"
#include "esp_crt_bundle.h"
#include "mbedtls/base64.h"
#include "audio_utils.h"

static const char *TAG = "atom_echo";

// Pin Configuration
#define BUTTON_PIN      39
#define LED_PIN         27
#define PDM_MIC_CLK     33
#define PDM_MIC_DATA    23
#define I2S_SPK_BCK     19
#define I2S_SPK_WS      33
#define I2S_SPK_DATA    22

// FreeRTOS event group to signal when we are connected
static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0

static uint32_t s_retry_num = 0;
static esp_timer_handle_t s_wifi_reconnect_timer = NULL;

static atomic_bool ws_connected = false;
static atomic_bool is_speaking = false;
static atomic_bool spk_drain_pending = false;
static atomic_bool clock_due = false;
static SemaphoreHandle_t i2s_mutex = NULL;
static esp_timer_handle_t s_spk_drain_timer = NULL;
static esp_websocket_client_handle_t ws_client = NULL;
static i2s_chan_handle_t rx_chan = NULL;
static i2s_chan_handle_t tx_chan = NULL;

// Buffers
#define AUDIO_CHUNK_SIZE 2048
#define JSON_BUF_SIZE 3072 // one microphone chunk in Base64 (2732 bytes) and its JSON wrapper
// Base64 is decoded in pieces of this many characters. A multiple of 8 keeps every piece
// on whole Base64 groups and whole 16-bit samples.
#define DECODE_CHARS 4096
#define DECODE_SAMPLES (DECODE_CHARS / 4 * 3 / 2)
// The microphone and the speaker are never open together, so each may use all of this
#define SPK_DMA_BLOCKS 12  // 512 stereo frames each: 256 ms, 24 KB
#define MIC_DMA_BLOCKS 24  // 512 mono frames each: 512 ms, 24 KB
#define DMA_BLOCK_FRAMES 512
#define SPK_DMA_DRAIN_DELAY_MS 350ULL // longer than the speaker's 256 ms of buffered audio
static uint8_t mic_buf[AUDIO_CHUNK_SIZE];
static int16_t pcm_buf[DECODE_SAMPLES];
static int16_t spk_buf[DECODE_SAMPLES * 2];
static char json_buf[JSON_BUF_SIZE];
static atomic_bool mic_settling = false; // drop the first chunk after the microphone powers up

// Figures for the summary logged after each reply
static atomic_uint spk_gaps = 0;     // times the speaker ran out of audio
static atomic_uint mic_overruns = 0; // microphone blocks lost since the last summary
static atomic_uint send_max_ms = 0;  // slowest microphone send since the last summary
static int64_t reply_asked_us = 0;   // when the user stopped speaking or the greeting was requested
static uint32_t reply_delay_ms = 0;
static size_t reply_samples = 0;
static size_t ws_largest_message = 0;
static TaskHandle_t audio_task = NULL;

static bool IRAM_ATTR on_spk_gap(i2s_chan_handle_t chan, i2s_event_data_t *event, void *ctx)
{
    atomic_fetch_add(&spk_gaps, 1);
    return false;
}

static bool IRAM_ATTR on_mic_overrun(i2s_chan_handle_t chan, i2s_event_data_t *event, void *ctx)
{
    atomic_fetch_add(&mic_overruns, 1);
    return false;
}

static void reply_log_summary(void)
{
    ESP_LOGI(TAG, "Reply: first audio after %lu ms, %lu ms long, %u gaps",
             (unsigned long)reply_delay_ms, (unsigned long)(reply_samples / 24), atomic_load(&spk_gaps));
    ESP_LOGI(TAG, "Health: microphone blocks lost %u, slowest send %u ms, largest message %u, free memory %u (lowest %u, largest block %u), spare stack %u and %u",
             atomic_exchange(&mic_overruns, 0), atomic_exchange(&send_max_ms, 0), (unsigned)ws_largest_message,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
             (unsigned)uxTaskGetStackHighWaterMark(NULL), (unsigned)(audio_task ? uxTaskGetStackHighWaterMark(audio_task) : 0));
}

// Pre-declare
void audio_init_mic(void);
void audio_init_spk(void);

static void wifi_reconnect_timer_cb(void *arg)
{
    (void)arg;
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_connect returned %s", esp_err_to_name(err));
    }
}

static void spk_drain_timer_cb(void *arg)
{
    (void)arg;
    if (atomic_load(&is_speaking)) {
        atomic_store(&spk_drain_pending, true);
    }
}

static void event_handler(void* arg, esp_event_base_t event_base,
                                int32_t event_id, void* event_data)
{
    (void)arg;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        uint32_t delay_ms = atom_echo_wifi_backoff_ms(s_retry_num);
        if (s_retry_num < 1000U) {
            s_retry_num++;
        }
        ESP_LOGW(TAG, "WiFi disconnected (attempt %lu), retrying in %lu ms",
                 (unsigned long)s_retry_num, (unsigned long)delay_ms);
        if (s_wifi_reconnect_timer) {
            esp_timer_stop(s_wifi_reconnect_timer);
            esp_timer_start_once(s_wifi_reconnect_timer, (uint64_t)delay_ms * 1000ULL);
        } else {
            esp_wifi_connect();
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "got ip:" IPSTR, IP2STR(&event->ip_info.ip));
        if (s_wifi_reconnect_timer) {
            esp_timer_stop(s_wifi_reconnect_timer);
        }
        s_retry_num = 0;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

void wifi_init_sta(void)
{
    s_wifi_event_group = xEventGroupCreate();

    const esp_timer_create_args_t reconnect_timer_args = {
        .callback = &wifi_reconnect_timer_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_reconn",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&reconnect_timer_args, &s_wifi_reconnect_timer));

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &event_handler,
                                                        NULL,
                                                        &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &event_handler,
                                                        NULL,
                                                        &instance_got_ip));

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = CONFIG_WIFI_SSID,
            .password = CONFIG_WIFI_PASSWORD,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA) );
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config) );
    ESP_ERROR_CHECK(esp_wifi_start() );
    // The board runs on USB power. Power saving would hold back incoming audio for up to 0.3 s.
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_LOGI(TAG, "wifi_init_sta finished.");

    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
            WIFI_CONNECTED_BIT,
            pdFALSE,
            pdFALSE,
            portMAX_DELAY);

    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "connected to ap SSID:%s", CONFIG_WIFI_SSID);
    }
}

void audio_init_mic(void) {
    if (tx_chan) {
        i2s_channel_disable(tx_chan);
        i2s_del_channel(tx_chan);
        tx_chan = NULL;
    }
    if (rx_chan) {
        return;
    }

    i2s_chan_config_t rx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    // Room for half a second, so that a slow network doesn't cut words out of a question
    rx_chan_cfg.dma_desc_num = MIC_DMA_BLOCKS;
    rx_chan_cfg.dma_frame_num = DMA_BLOCK_FRAMES;
    esp_err_t err = i2s_new_channel(&rx_chan_cfg, NULL, &rx_chan);
    if (err != ESP_OK) return;

    i2s_pdm_rx_config_t pdm_rx_cfg = {
        .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(24000),
        .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .clk = PDM_MIC_CLK,
            .din = PDM_MIC_DATA,
            .invert_flags = {
                .clk_inv = false,
            },
        },
    };
    i2s_channel_init_pdm_rx_mode(rx_chan, &pdm_rx_cfg);
    const i2s_event_callbacks_t callbacks = { .on_recv_q_ovf = on_mic_overrun };
    i2s_channel_register_event_callback(rx_chan, &callbacks, NULL);
    i2s_channel_enable(rx_chan);
    atomic_store(&mic_settling, true);
    ESP_LOGI(TAG, "Initialized PDM Microphone at 24kHz");
}

void audio_init_spk(void) {
    if (rx_chan) {
        i2s_channel_disable(rx_chan);
        i2s_del_channel(rx_chan);
        rx_chan = NULL;
    }
    if (tx_chan) {
        return;
    }

    i2s_chan_config_t tx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    tx_chan_cfg.dma_desc_num = SPK_DMA_BLOCKS;
    tx_chan_cfg.dma_frame_num = DMA_BLOCK_FRAMES;
    tx_chan_cfg.auto_clear = true;
    esp_err_t err = i2s_new_channel(&tx_chan_cfg, &tx_chan, NULL);
    if (err != ESP_OK) return;

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(24000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_SPK_BCK,
            .ws   = I2S_SPK_WS,
            .dout = I2S_SPK_DATA,
            .din  = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };

    err = i2s_channel_init_std_mode(tx_chan, &std_cfg);
    const i2s_event_callbacks_t callbacks = { .on_send_q_ovf = on_spk_gap };
    i2s_channel_register_event_callback(tx_chan, &callbacks, NULL);
    i2s_channel_enable(tx_chan);
    ESP_LOGI(TAG, "Initialized I2S Speaker at 24kHz");
}

#define MAX_WS_RX_BUF 40960
// A send that times out makes the WebSocket client drop the whole connection, so
// this has to outlast ordinary Wi-Fi stalls and TCP retransmissions.
#define WS_AUDIO_SEND_TIMEOUT_MS 5000
#define WS_CTRL_SEND_TIMEOUT_MS  2000
static char ws_rx_buf[MAX_WS_RX_BUF];
static atom_echo_ws_rx_t ws_rx = {
    .buf = ws_rx_buf,
    .capacity = sizeof(ws_rx_buf),
    .len = 0,
    .receiving_text = false,
};

// Safe from any task: the client has its own lock, which the task that runs
// websocket_event_handler already holds. A second lock here could leave that task and the
// audio task waiting for each other.
static int ws_send_text(const char *data, size_t len, TickType_t timeout_ticks)
{
    if (!ws_client || !data || len == 0 || !atomic_load(&ws_connected)) {
        return -1;
    }
    return esp_websocket_client_send_text(ws_client, data, (int)len, timeout_ticks);
}

static void clock_start(void)
{
    setenv("TZ", CONFIG_LOCAL_TIMEZONE, 1);
    tzset();
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_err_t err = esp_netif_sntp_init(&config);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not start the clock: %s", esp_err_to_name(err));
    }
}

// Tell the model the date and time when a session opens and each time the user starts
// speaking, so that it arrives just before the question. Only the audio task may call
// this: it shares json_buf.
static void clock_send_if_due(void)
{
    if (!atomic_exchange(&clock_due, false)) {
        return;
    }
    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    size_t len = atom_echo_format_clock_event(json_buf, sizeof(json_buf), &local);
    if (len == 0 || ws_send_text(json_buf, len, pdMS_TO_TICKS(WS_AUDIO_SEND_TIMEOUT_MS)) < 0) {
        atomic_store(&clock_due, true); // clock not set yet, or not sent: try again later
        return;
    }
    ESP_LOGI(TAG, "Sent the date and time: %04d-%02d-%02d %02d:%02d",
             local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min);
}

// Decode and play one Base64 chunk of the reply, a piece at a time. The caller holds i2s_mutex.
static void speaker_play(const char *base64, size_t len)
{
    while (len > 0) {
        size_t piece = len < DECODE_CHARS ? len : DECODE_CHARS;
        size_t bytes = 0;
        int err = mbedtls_base64_decode((unsigned char *)pcm_buf, sizeof(pcm_buf), &bytes,
                                        (const unsigned char *)base64, piece);
        if (err != 0) {
            ESP_LOGE(TAG, "Base64 decode error: %d, len: %zu", err, piece);
            return;
        }
        size_t samples = bytes / sizeof(int16_t);
        atom_echo_pcm_mono_to_stereo_gain(pcm_buf, spk_buf, samples, 4);
        size_t written = 0;
        i2s_channel_write(tx_chan, spk_buf, samples * 2 * sizeof(int16_t), &written, 2000);
        reply_samples += samples;
        base64 += piece;
        len -= piece;
    }
}

static bool json_type_matches(const char *type_start, size_t type_len, const char *expected)
{
    size_t expected_len = strlen(expected);
    return type_len == expected_len && memcmp(type_start, expected, expected_len) == 0;
}

static const char session_setup[] =
    "{\"type\":\"session.update\",\"session\":{\"type\":\"realtime\","
    "\"instructions\":\"You are a friendly voice assistant in a small speaker on a desk. "
    "Speak the user's language. Answer in one to three short sentences unless they ask for more. "
    "If the latest audio is silence, background noise, TV, music or speech not addressed to you, "
    "call wait_for_user and say nothing. If someone asks you something you could not hear clearly, "
    "briefly ask them to repeat it.\","
    "\"tools\":[{\"type\":\"function\",\"name\":\"wait_for_user\",\"description\":\"Call this when the "
    "latest audio does not need a spoken response, such as silence, background noise, TV, music, a side "
    "conversation or speech not addressed to the assistant. It ends the turn without a spoken reply.\","
    "\"parameters\":{\"type\":\"object\",\"properties\":{},\"required\":[]}}],"
    "\"audio\":{\"input\":{\"noise_reduction\":{\"type\":\"far_field\"}},"
    "\"output\":{\"voice\":\"" CONFIG_OPENAI_VOICE "\"}},"
    // Remember the last few minutes only, which keeps an hour-long session quick and cheap
    "\"truncation\":{\"type\":\"retention_ratio\",\"retention_ratio\":0.8,"
    "\"token_limits\":{\"post_instructions\":8000}}}}";

static const char greeting[] =
    "{\"type\":\"response.create\",\"response\":{\"instructions\":\"Greet the user warmly in one short "
    "sentence as their ATOM Echo voice assistant, and say you are ready to help.\"}}";
static bool greeted = false;

static void websocket_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;
    switch (event_id) {
        case WEBSOCKET_EVENT_CONNECTED:
            ESP_LOGI(TAG, "WEBSOCKET_EVENT_CONNECTED");
            atom_echo_ws_rx_reset(&ws_rx);
            atomic_store(&clock_due, true);
            reply_asked_us = esp_timer_get_time();
            atomic_store(&mic_overruns, 0); // nobody listens before the connection is up
            atomic_store(&ws_connected, true);
            ws_send_text(session_setup, strlen(session_setup), pdMS_TO_TICKS(WS_CTRL_SEND_TIMEOUT_MS));
            // OpenAI ends every session after an hour, so greet only once after power-up
            if (!greeted) {
                greeted = ws_send_text(greeting, strlen(greeting), pdMS_TO_TICKS(WS_CTRL_SEND_TIMEOUT_MS)) > 0;
            }
            break;

        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED:
            ESP_LOGI(TAG, "WEBSOCKET_EVENT_DISCONNECTED");
            atomic_store(&ws_connected, false);
            if (s_spk_drain_timer) {
                esp_timer_stop(s_spk_drain_timer);
            }
            atomic_store(&spk_drain_pending, false);
            atom_echo_ws_rx_reset(&ws_rx);
            if (!i2s_mutex || xSemaphoreTake(i2s_mutex, portMAX_DELAY) == pdTRUE) {
                if (atomic_exchange(&is_speaking, false) || rx_chan == NULL) {
                    audio_init_mic();
                }
                if (i2s_mutex) {
                    xSemaphoreGive(i2s_mutex);
                }
            }
            break;

        case WEBSOCKET_EVENT_DATA:
            if (!data) {
                break;
            }
            {
                size_t msg_len = 0;
                atom_echo_ws_rx_status_t status = atom_echo_ws_rx_feed(
                    &ws_rx,
                    data->op_code,
                    data->data_ptr,
                    data->data_len,
                    data->payload_offset,
                    data->payload_len,
                    data->fin,
                    &msg_len
                );
                if (status == ATOM_ECHO_WS_RX_OVERFLOW) {
                    ESP_LOGE(TAG, "WS rx buffer overflow! Dropping frame. data_len=%d", data->data_len);
                    break;
                }
                if (status == ATOM_ECHO_WS_RX_COMPLETE && msg_len > 0) {
                    const char *payload = ws_rx_buf;
                    if (msg_len > ws_largest_message) {
                        ws_largest_message = msg_len;
                    }
                    const char *event_type = NULL;
                    size_t event_type_len = 0;
                    if (!atom_echo_extract_json_type(payload, &event_type, &event_type_len)) {
                        break;
                    }

                    if (json_type_matches(event_type, event_type_len, "response.output_audio.delta") ||
                        json_type_matches(event_type, event_type_len, "response.audio.delta")) {
                        if (s_spk_drain_timer) {
                            esp_timer_stop(s_spk_drain_timer);
                        }
                        atomic_store(&spk_drain_pending, false);

                        const char *delta_start = NULL;
                        size_t delta_len = 0;
                        if (atom_echo_extract_json_delta(payload, &delta_start, &delta_len) && delta_len > 0) {
                            if (!i2s_mutex || xSemaphoreTake(i2s_mutex, portMAX_DELAY) == pdTRUE) {
                                if (!atomic_load(&is_speaking) || tx_chan == NULL) {
                                    atomic_store(&is_speaking, true);
                                    audio_init_spk();
                                    reply_delay_ms = (uint32_t)((esp_timer_get_time() - reply_asked_us) / 1000);
                                    reply_samples = 0;
                                    atomic_store(&spk_gaps, 0);
                                }
                                if (tx_chan) {
                                    speaker_play(delta_start, delta_len);
                                }
                                if (i2s_mutex) {
                                    xSemaphoreGive(i2s_mutex);
                                }
                            }
                        }
                    } else if (json_type_matches(event_type, event_type_len, "response.done")) {
                        const char *status = NULL;
                        size_t status_len = 0;
                        if (atom_echo_find_json_string(payload, "status", &status, &status_len) &&
                            json_type_matches(status, status_len, "failed")) {
                            const char *details = strstr(payload, "\"status_details\"");
                            ESP_LOGE(TAG, "OpenAI could not reply: %.400s", details ? details : payload);
                        }
                        const char *call_id = NULL;
                        size_t call_id_len = 0;
                        if (atom_echo_find_json_string(payload, "call_id", &call_id, &call_id_len)) {
                            // wait_for_user is the only tool. Close the call without asking for a reply.
                            char result[256];
                            size_t result_len = atom_echo_format_tool_result(result, sizeof(result), call_id, call_id_len);
                            ws_send_text(result, result_len, pdMS_TO_TICKS(WS_CTRL_SEND_TIMEOUT_MS));
                            ESP_LOGI(TAG, "Heard something that needed no reply");
                        }
                        if (atomic_load(&is_speaking)) {
                            if (s_spk_drain_timer) {
                                if (!esp_timer_is_active(s_spk_drain_timer)) {
                                    ESP_LOGI(TAG, "Response done, scheduling non-blocking switch to mic");
                                    reply_log_summary();
                                    esp_timer_start_once(s_spk_drain_timer, SPK_DMA_DRAIN_DELAY_MS * 1000ULL);
                                }
                            } else {
                                atomic_store(&spk_drain_pending, true);
                            }
                        }
                    } else if (json_type_matches(event_type, event_type_len, "input_audio_buffer.speech_started")) {
                        atomic_store(&clock_due, true);
                    } else if (json_type_matches(event_type, event_type_len, "input_audio_buffer.speech_stopped")) {
                        reply_asked_us = esp_timer_get_time();
                    } else if (json_type_matches(event_type, event_type_len, "error")) {
                        ESP_LOGE(TAG, "OpenAI reported an error: %.400s", payload);
                    }
                }
            }
            break;

        case WEBSOCKET_EVENT_ERROR:
            ESP_LOGE(TAG, "WEBSOCKET_EVENT_ERROR, HTTP status %d",
                     data ? data->error_handle.esp_ws_handshake_status_code : 0);
            break;
    }
}

void audio_record_task(void *pvParameters)
{
    (void)pvParameters;
    size_t bytes_read = 0;
    size_t base64_len = 0;
    static const char head[] = "{\"type\":\"input_audio_buffer.append\",\"audio\":\"";
    static const char tail[] = "\"}";
    const size_t head_len = sizeof(head) - 1;

    while (1) {
        if (atomic_load(&spk_drain_pending)) {
            if (!i2s_mutex || xSemaphoreTake(i2s_mutex, portMAX_DELAY) == pdTRUE) {
                if (atomic_exchange(&spk_drain_pending, false)) {
                    atomic_store(&is_speaking, false);
                    audio_init_mic();
                }
                if (i2s_mutex) {
                    xSemaphoreGive(i2s_mutex);
                }
            }
        }

        if (atomic_load(&ws_connected) && !atomic_load(&is_speaking)) {
            clock_send_if_due();
            esp_err_t err = ESP_FAIL;
            bytes_read = 0;
            if (!i2s_mutex || xSemaphoreTake(i2s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                if (atomic_load(&ws_connected) && !atomic_load(&is_speaking) && rx_chan != NULL) {
                    err = i2s_channel_read(rx_chan, mic_buf, AUDIO_CHUNK_SIZE, &bytes_read, pdMS_TO_TICKS(50));
                }
                if (i2s_mutex) {
                    xSemaphoreGive(i2s_mutex);
                }
            }

            if (err == ESP_OK && bytes_read > 0 && atomic_load(&ws_connected) && !atomic_load(&is_speaking)) {
                if (atomic_exchange(&mic_settling, false)) {
                    continue;
                }
                // Encode straight into the message. The clock event shares json_buf, so the
                // wrapper is written each time.
                memcpy(json_buf, head, head_len);
                int b64_err = mbedtls_base64_encode((unsigned char *)json_buf + head_len,
                                                    sizeof(json_buf) - head_len - sizeof(tail),
                                                    &base64_len, mic_buf, bytes_read);
                if (b64_err != 0) {
                    ESP_LOGE(TAG, "Base64 encode error: %d", b64_err);
                    continue;
                }
                memcpy(json_buf + head_len + base64_len, tail, sizeof(tail));
                size_t len = head_len + base64_len + sizeof(tail) - 1;
                int64_t send_start = esp_timer_get_time();
                ws_send_text(json_buf, len, pdMS_TO_TICKS(WS_AUDIO_SEND_TIMEOUT_MS));
                uint32_t send_ms = (uint32_t)((esp_timer_get_time() - send_start) / 1000);
                // A send that overlaps the start of a reply waits for the speaker, not the network
                if (!atomic_load(&is_speaking) && send_ms > atomic_load(&send_max_ms)) {
                    atomic_store(&send_max_ms, send_ms);
                }
            } else if (err != ESP_OK) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "M5Stack ATOM Echo Voice Assistant starting...");

    i2s_mutex = xSemaphoreCreateMutex();
    if (!i2s_mutex) {
        ESP_LOGE(TAG, "Failed to create the audio mutex");
        return;
    }

    const esp_timer_create_args_t spk_drain_timer_args = {
        .callback = &spk_drain_timer_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "spk_drain",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&spk_drain_timer_args, &s_spk_drain_timer) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create speaker drain timer");
        s_spk_drain_timer = NULL;
    }

    // Initialize NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
      ESP_ERROR_CHECK(nvs_flash_erase());
      ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    wifi_init_sta();
    clock_start();

    // Init Audio in Mic Mode
    audio_init_mic();

    if (strlen(CONFIG_OPENAI_API_KEY) == 0) {
        ESP_LOGE(TAG, "CONFIG_OPENAI_API_KEY is empty! Set it via idf.py menuconfig.");
        return;
    }

    // Configure WebSocket to OpenAI
    esp_websocket_client_config_t ws_cfg = {
        .uri = "wss://api.openai.com/v1/realtime?model=" CONFIG_OPENAI_MODEL,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 8192,
        .task_stack = 6144, // the default 4096 left about 600 bytes
        .network_timeout_ms = 30000,
        .reconnect_timeout_ms = 2000,
        .enable_close_reconnect = true, // OpenAI closes every session after 60 minutes
    };

    ws_client = esp_websocket_client_init(&ws_cfg);
    if (!ws_client) {
        ESP_LOGE(TAG, "Failed to initialize WebSocket client");
        return;
    }

    char auth_header[256];
    int auth_len = snprintf(auth_header, sizeof(auth_header), "Bearer %s", CONFIG_OPENAI_API_KEY);
    if (auth_len <= 0 || (size_t)auth_len >= sizeof(auth_header)) {
        ESP_LOGE(TAG, "Authorization header too long or invalid");
        esp_websocket_client_destroy(ws_client);
        ws_client = NULL;
        return;
    }
    esp_websocket_client_append_header(ws_client, "Authorization", auth_header);

    esp_websocket_register_events(ws_client, WEBSOCKET_EVENT_ANY, websocket_event_handler, (void *)ws_client);
    esp_websocket_client_start(ws_client);

    xTaskCreate(audio_record_task, "audio_record_task", 5120, NULL, 5, &audio_task);
}

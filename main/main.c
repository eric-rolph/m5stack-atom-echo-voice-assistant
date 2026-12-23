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
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif_sntp.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "driver/i2s_pdm.h"
#include "driver/i2s_std.h"
#include "driver/gpio.h"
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
static SemaphoreHandle_t ws_send_mutex = NULL;
static SemaphoreHandle_t i2s_mutex = NULL;
static esp_timer_handle_t s_spk_drain_timer = NULL;
static esp_websocket_client_handle_t ws_client = NULL;
static i2s_chan_handle_t rx_chan = NULL;
static i2s_chan_handle_t tx_chan = NULL;

// Buffers
#define AUDIO_CHUNK_SIZE 2048
#define SPK_DMA_DRAIN_DELAY_MS 600ULL
static uint8_t mic_buf[AUDIO_CHUNK_SIZE];
static uint8_t spk_buf[8192];
static unsigned char base64_buf[AUDIO_CHUNK_SIZE * 2];
static char json_buf[AUDIO_CHUNK_SIZE * 2 + 256];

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
    i2s_channel_enable(rx_chan);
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
    tx_chan_cfg.dma_desc_num = 12; // 256ms buffer for jitter
    tx_chan_cfg.dma_frame_num = 512;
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
static uint8_t decode_buf[((MAX_WS_RX_BUF * 3) / 4) + 256];

static int ws_send_text_locked(const char *data, size_t len, TickType_t timeout_ticks)
{
    if (!ws_client || !data || len == 0 || !atomic_load(&ws_connected)) {
        return -1;
    }
    if (ws_send_mutex && xSemaphoreTake(ws_send_mutex, timeout_ticks) != pdTRUE) {
        return -1;
    }
    int sent = -1;
    if (ws_client && atomic_load(&ws_connected)) {
        sent = esp_websocket_client_send_text(ws_client, data, (int)len, timeout_ticks);
    }
    if (ws_send_mutex) {
        xSemaphoreGive(ws_send_mutex);
    }
    return sent;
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
    if (len == 0 || ws_send_text_locked(json_buf, len, pdMS_TO_TICKS(WS_AUDIO_SEND_TIMEOUT_MS)) < 0) {
        atomic_store(&clock_due, true); // clock not set yet, or not sent: try again later
        return;
    }
    ESP_LOGI(TAG, "Sent the date and time: %04d-%02d-%02d %02d:%02d",
             local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min);
}

static bool json_type_matches(const char *type_start, size_t type_len, const char *expected)
{
    size_t expected_len = strlen(expected);
    return type_len == expected_len && memcmp(type_start, expected, expected_len) == 0;
}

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
            {
                const char* initial_greeting = "{\"type\":\"response.create\",\"response\":{\"instructions\":\"Greet the user warmly and introduce yourself as their ATOM Echo Voice Assistant. Say you are ready to help.\"}}";
                if (!ws_send_mutex || xSemaphoreTake(ws_send_mutex, pdMS_TO_TICKS(WS_CTRL_SEND_TIMEOUT_MS)) == pdTRUE) {
                    atomic_store(&ws_connected, true);
                    if (ws_client) {
                        esp_websocket_client_send_text(
                            ws_client,
                            initial_greeting,
                            (int)strlen(initial_greeting),
                            pdMS_TO_TICKS(WS_CTRL_SEND_TIMEOUT_MS)
                        );
                    }
                    if (ws_send_mutex) {
                        xSemaphoreGive(ws_send_mutex);
                    }
                } else {
                    atomic_store(&ws_connected, true);
                }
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
                            size_t decoded_len = 0;
                            int err = mbedtls_base64_decode(
                                decode_buf,
                                sizeof(decode_buf),
                                &decoded_len,
                                (const unsigned char *)delta_start,
                                delta_len
                            );
                            if (err != 0) {
                                ESP_LOGE(TAG, "Base64 decode error: %d, len: %zu", err, delta_len);
                            } else if (decoded_len > 0) {
                                if (!i2s_mutex || xSemaphoreTake(i2s_mutex, portMAX_DELAY) == pdTRUE) {
                                    if (!atomic_load(&is_speaking) || tx_chan == NULL) {
                                        atomic_store(&is_speaking, true);
                                        audio_init_spk();
                                    }
                                    if (tx_chan) {
                                        const int16_t *in_samples = (const int16_t *)decode_buf;
                                        size_t num_samples = decoded_len / 2;
                                        size_t chunk_samples = 2048; // 2048 mono samples -> 8192 bytes stereo
                                        int16_t *spk_buf_16 = (int16_t *)spk_buf;

                                        for (size_t i = 0; i < num_samples; i += chunk_samples) {
                                            size_t samples_to_process = (num_samples - i > chunk_samples) ? chunk_samples : (num_samples - i);
                                            atom_echo_pcm_mono_to_stereo_gain(in_samples + i, spk_buf_16, samples_to_process, 4);
                                            size_t written = 0;
                                            i2s_channel_write(tx_chan, spk_buf, samples_to_process * 4, &written, pdMS_TO_TICKS(2000));
                                        }
                                    }
                                    if (i2s_mutex) {
                                        xSemaphoreGive(i2s_mutex);
                                    }
                                }
                            }
                        }
                    } else if (json_type_matches(event_type, event_type_len, "response.output_audio.done") ||
                               json_type_matches(event_type, event_type_len, "response.audio.done") ||
                               json_type_matches(event_type, event_type_len, "response.done")) {
                        if (atomic_load(&is_speaking)) {
                            if (s_spk_drain_timer) {
                                if (!esp_timer_is_active(s_spk_drain_timer)) {
                                    ESP_LOGI(TAG, "Response done, scheduling non-blocking switch to mic");
                                    esp_timer_start_once(s_spk_drain_timer, SPK_DMA_DRAIN_DELAY_MS * 1000ULL);
                                }
                            } else {
                                atomic_store(&spk_drain_pending, true);
                            }
                        }
                    } else if (json_type_matches(event_type, event_type_len, "input_audio_buffer.speech_started")) {
                        atomic_store(&clock_due, true);
                    }
                }
            }
            break;

        case WEBSOCKET_EVENT_ERROR:
            ESP_LOGE(TAG, "WEBSOCKET_EVENT_ERROR");
            break;
    }
}

void audio_record_task(void *pvParameters)
{
    (void)pvParameters;
    size_t bytes_read = 0;
    size_t base64_len = 0;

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
                int b64_err = mbedtls_base64_encode(base64_buf, sizeof(base64_buf), &base64_len, mic_buf, bytes_read);
                if (b64_err != 0 || base64_len >= sizeof(base64_buf)) {
                    ESP_LOGE(TAG, "Base64 encode error: %d", b64_err);
                    continue;
                }
                base64_buf[base64_len] = '\0';

                int len = snprintf(json_buf, sizeof(json_buf), "{\"type\":\"input_audio_buffer.append\",\"audio\":\"%s\"}", base64_buf);
                if (len > 0 && (size_t)len < sizeof(json_buf)) {
                    ws_send_text_locked(json_buf, (size_t)len, pdMS_TO_TICKS(WS_AUDIO_SEND_TIMEOUT_MS));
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

    ws_send_mutex = xSemaphoreCreateMutex();
    i2s_mutex = xSemaphoreCreateMutex();
    if (!ws_send_mutex || !i2s_mutex) {
        ESP_LOGE(TAG, "Failed to create synchronization mutexes");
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
        .uri = "wss://api.openai.com/v1/realtime?model=gpt-realtime-2.1-mini",
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 8192,
        .network_timeout_ms = 30000,
        .reconnect_timeout_ms = 5000,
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

    xTaskCreate(audio_record_task, "audio_record_task", 5120, NULL, 5, NULL);

    while(1) {
        vTaskDelay(1000 / portTICK_PERIOD_MS);
    }
}

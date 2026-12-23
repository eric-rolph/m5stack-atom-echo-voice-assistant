#ifndef ATOM_ECHO_AUDIO_UTILS_H
#define ATOM_ECHO_AUDIO_UTILS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/**
 * Convert mono 16-bit PCM samples to interleaved stereo with integer gain
 * and int16 saturation clamping.
 *
 * out_stereo must have capacity for at least 2 * num_samples int16_t values.
 */
static inline void atom_echo_pcm_mono_to_stereo_gain(
    const int16_t *in_mono,
    int16_t *out_stereo,
    size_t num_samples,
    int32_t gain
) {
    if (!in_mono || !out_stereo) {
        return;
    }
    for (size_t i = 0; i < num_samples; i++) {
        int64_t val = (int64_t)in_mono[i] * (int64_t)gain;
        if (val > INT16_MAX) {
            val = INT16_MAX;
        } else if (val < INT16_MIN) {
            val = INT16_MIN;
        }
        int16_t clamped = (int16_t)val;
        out_stereo[i * 2] = clamped;
        out_stereo[i * 2 + 1] = clamped;
    }
}

static inline bool atom_echo_is_json_ws(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/**
 * Locate the value slice for the first `"<key>":"<value>"` inside an OpenAI
 * Realtime JSON payload without mutating the input string.
 *
 * Returns true on match and writes the start pointer and byte length to
 * *out_start and *out_len. Rejects non-string values (e.g. null, numbers).
 * Meant for values without escaped quotes, such as Base64 audio and status names.
 */
static inline bool atom_echo_find_json_string(
    const char *json_payload,
    const char *key,
    const char **out_start,
    size_t *out_len
) {
    if (!json_payload || !key || !out_start || !out_len) {
        return false;
    }
    size_t key_len = strlen(key);
    const char *search = json_payload;
    while (key_len > 0 && (search = strstr(search, key)) != NULL) {
        const char *p = search + key_len;
        if (search == json_payload || search[-1] != '"' || *p != '"') {
            search = p;
            continue;
        }
        p++;
        while (atom_echo_is_json_ws(*p)) {
            p++;
        }
        if (*p != ':') {
            search = p;
            continue;
        }
        p++;
        while (atom_echo_is_json_ws(*p)) {
            p++;
        }
        if (*p != '"') {
            return false;
        }
        const char *val_start = p + 1;
        const char *val_end = strchr(val_start, '"');
        if (!val_end) {
            return false;
        }
        *out_start = val_start;
        *out_len = (size_t)(val_end - val_start);
        return true;
    }
    return false;
}

/** Locate the audio in a `"delta":"<Base64>"` event. */
static inline bool atom_echo_extract_json_delta(
    const char *json_payload,
    const char **out_start,
    size_t *out_len
) {
    return atom_echo_find_json_string(json_payload, "delta", out_start, out_len);
}

typedef enum {
    ATOM_ECHO_WS_RX_IGNORED = 0,
    ATOM_ECHO_WS_RX_INCOMPLETE,
    ATOM_ECHO_WS_RX_COMPLETE,
    ATOM_ECHO_WS_RX_OVERFLOW
} atom_echo_ws_rx_status_t;

typedef struct {
    char *buf;
    size_t capacity;
    size_t len;
    bool receiving_text;
} atom_echo_ws_rx_t;

static inline void atom_echo_ws_rx_init(atom_echo_ws_rx_t *rx, char *buf, size_t capacity) {
    if (!rx) {
        return;
    }
    rx->buf = buf;
    rx->capacity = capacity;
    rx->len = 0;
    rx->receiving_text = false;
}

static inline void atom_echo_ws_rx_reset(atom_echo_ws_rx_t *rx) {
    if (!rx) {
        return;
    }
    rx->len = 0;
    rx->receiving_text = false;
}

/**
 * Reassemble potentially chunked and/or multi-frame WebSocket text messages
 * into a fixed-capacity buffer with trailing NUL termination.
 *
 * Handles RFC 6455 fragmentation (op_code 0x01 followed by 0x00 continuation
 * frames until fin == true), ignores stray continuations and non-text frames,
 * and drops oversized messages cleanly without corrupting subsequent messages.
 */
static inline atom_echo_ws_rx_status_t atom_echo_ws_rx_feed(
    atom_echo_ws_rx_t *rx,
    uint8_t op_code,
    const char *data_ptr,
    int data_len,
    int payload_offset,
    int payload_len,
    bool fin,
    size_t *out_len
) {
    if (out_len) {
        *out_len = 0;
    }
    if (!rx || !rx->buf || rx->capacity == 0) {
        return ATOM_ECHO_WS_RX_IGNORED;
    }
    if (op_code != 0x01 && op_code != 0x00) {
        return ATOM_ECHO_WS_RX_IGNORED;
    }
    if (data_len < 0 || payload_offset < 0 || payload_len < 0 ||
        payload_offset > payload_len ||
        data_len > payload_len - payload_offset ||
        (data_len > 0 && !data_ptr)) {
        atom_echo_ws_rx_reset(rx);
        return ATOM_ECHO_WS_RX_IGNORED;
    }

    if (op_code == 0x01 && payload_offset == 0) {
        rx->len = 0;
        rx->receiving_text = true;
    } else if (op_code == 0x01 && payload_offset > 0) {
        if (!rx->receiving_text) {
            return ATOM_ECHO_WS_RX_IGNORED;
        }
        if ((size_t)payload_offset != rx->len) {
            atom_echo_ws_rx_reset(rx);
            return ATOM_ECHO_WS_RX_IGNORED;
        }
    } else {
        if (!rx->receiving_text) {
            return ATOM_ECHO_WS_RX_IGNORED;
        }
    }

    if (data_len > 0) {
        size_t ulen = (size_t)data_len;
        /* Reserve 1 byte for trailing NUL terminator */
        if (ulen >= rx->capacity - rx->len) {
            atom_echo_ws_rx_reset(rx);
            return ATOM_ECHO_WS_RX_OVERFLOW;
        }
        memcpy(rx->buf + rx->len, data_ptr, ulen);
        rx->len += ulen;
    }

    bool frame_complete = (data_len == payload_len - payload_offset);
    if (frame_complete && fin) {
        rx->buf[rx->len] = '\0';
        if (out_len) {
            *out_len = rx->len;
        }
        rx->len = 0;
        rx->receiving_text = false;
        return ATOM_ECHO_WS_RX_COMPLETE;
    }

    return ATOM_ECHO_WS_RX_INCOMPLETE;
}

static inline uint32_t atom_echo_wifi_backoff_ms(uint32_t retry_count) {
    const uint32_t max_backoff_ms = 30000U;
    const uint32_t base_backoff_ms = 500U;
    if (retry_count >= 6U) {
        return max_backoff_ms;
    }
    uint32_t delay = base_backoff_ms << retry_count;
    return (delay > max_backoff_ms) ? max_backoff_ms : delay;
}

static inline const char *atom_echo_skip_json_ws(const char *p) {
    while (atom_echo_is_json_ws(*p)) {
        p++;
    }
    return p;
}

static inline const char *atom_echo_scan_json_string(const char *quote_start) {
    if (!quote_start || *quote_start != '"') {
        return NULL;
    }
    const char *p = quote_start + 1;
    while (*p != '\0') {
        if (*p == '\\') {
            p++;
            if (*p == '\0') {
                return NULL;
            }
            p++;
            continue;
        }
        if (*p == '"') {
            return p;
        }
        p++;
    }
    return NULL;
}

/**
 * Extract the string value of the top-level `"type"` key from a JSON object
 * without heap allocation or mutating the input buffer.
 */
static inline bool atom_echo_extract_json_type(
    const char *json_payload,
    const char **out_start,
    size_t *out_len
) {
    if (!json_payload || !out_start || !out_len) {
        return false;
    }
    const char *p = atom_echo_skip_json_ws(json_payload);
    if (*p != '{') {
        return false;
    }

    int depth = 0;
    while (*p != '\0') {
        char c = *p;
        if (c == '{' || c == '[') {
            depth++;
            p++;
        } else if (c == '}' || c == ']') {
            depth--;
            p++;
            if (depth <= 0) {
                break;
            }
        } else if (c == '"') {
            const char *end_quote = atom_echo_scan_json_string(p);
            if (!end_quote) {
                return false;
            }
            size_t str_len = (size_t)(end_quote - (p + 1));
            const char *after = atom_echo_skip_json_ws(end_quote + 1);
            if (depth == 1 && *after == ':' &&
                str_len == 4 && memcmp(p + 1, "type", 4) == 0) {
                const char *val = atom_echo_skip_json_ws(after + 1);
                if (*val != '"') {
                    return false;
                }
                const char *val_end = atom_echo_scan_json_string(val);
                if (!val_end) {
                    return false;
                }
                *out_start = val + 1;
                *out_len = (size_t)(val_end - (val + 1));
                return true;
            }
            p = end_quote + 1;
        } else {
            p++;
        }
    }
    return false;
}

static inline bool atom_echo_json_type_equals(const char *json_payload, const char *expected_type) {
    if (!json_payload || !expected_type) {
        return false;
    }
    const char *type_start = NULL;
    size_t type_len = 0;
    if (!atom_echo_extract_json_type(json_payload, &type_start, &type_len)) {
        return false;
    }
    size_t expected_len = strlen(expected_type);
    return type_len == expected_len && memcmp(type_start, expected_type, expected_len) == 0;
}

/**
 * Write the Realtime API event that tells the model the local date and time.
 *
 * Returns the length written, or 0 if the clock has not been set yet or the
 * event does not fit.
 */
static inline size_t atom_echo_format_clock_event(char *out, size_t capacity, const struct tm *local) {
    if (!out || capacity == 0) {
        return 0;
    }
    out[0] = '\0';
    /* The clock starts in 1970 and jumps to the real date once SNTP answers */
    if (!local || local->tm_year < 2026 - 1900) {
        return 0;
    }
    char when[64];
    if (strftime(when, sizeof(when), "%A, %d %B %Y, %H:%M", local) == 0) {
        return 0;
    }
    int len = snprintf(
        out,
        capacity,
        "{\"type\":\"conversation.item.create\",\"item\":{\"type\":\"message\",\"role\":\"system\","
        "\"content\":[{\"type\":\"input_text\",\"text\":\"The local date and time is now %s. "
        "Use it when the user asks about the date or time.\"}]}}",
        when
    );
    if (len <= 0 || (size_t)len >= capacity) {
        out[0] = '\0';
        return 0;
    }
    return (size_t)len;
}

/**
 * Write the event that closes a tool call which needs no reply.
 *
 * Returns the length written, or 0 if the event does not fit.
 */
static inline size_t atom_echo_format_tool_result(char *out, size_t capacity, const char *call_id, size_t call_id_len) {
    if (!out || capacity == 0) {
        return 0;
    }
    out[0] = '\0';
    if (!call_id || call_id_len == 0 || call_id_len >= capacity) {
        return 0;
    }
    int len = snprintf(
        out,
        capacity,
        "{\"type\":\"conversation.item.create\",\"item\":{\"type\":\"function_call_output\","
        "\"call_id\":\"%.*s\",\"output\":\"ok\"}}",
        (int)call_id_len,
        call_id
    );
    if (len <= 0 || (size_t)len >= capacity) {
        out[0] = '\0';
        return 0;
    }
    return (size_t)len;
}

#endif /* ATOM_ECHO_AUDIO_UTILS_H */

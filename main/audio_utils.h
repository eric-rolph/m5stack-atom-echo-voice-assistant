#ifndef ATOM_ECHO_AUDIO_UTILS_H
#define ATOM_ECHO_AUDIO_UTILS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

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
 * Locate the value slice for `"delta":"<value>"` inside an OpenAI Realtime
 * JSON payload without mutating the input string.
 *
 * Returns true on match and writes the start pointer and byte length to
 * *out_start and *out_len. Rejects non-string values (e.g. null, numbers).
 */
static inline bool atom_echo_extract_json_delta(
    const char *json_payload,
    const char **out_start,
    size_t *out_len
) {
    if (!json_payload || !out_start || !out_len) {
        return false;
    }
    const char *search = json_payload;
    while ((search = strstr(search, "\"delta\"")) != NULL) {
        const char *p = search + 7;
        while (atom_echo_is_json_ws(*p)) {
            p++;
        }
        if (*p != ':') {
            search += 7;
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

#endif /* ATOM_ECHO_AUDIO_UTILS_H */

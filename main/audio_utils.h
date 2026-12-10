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
        int32_t val = (int32_t)in_mono[i] * gain;
        if (val > 32767) {
            val = 32767;
        } else if (val < -32768) {
            val = -32768;
        }
        int16_t clamped = (int16_t)val;
        out_stereo[i * 2] = clamped;
        out_stereo[i * 2 + 1] = clamped;
    }
}

/**
 * Locate the value slice for `"delta":"<value>"` inside an OpenAI Realtime
 * JSON payload without mutating the input string.
 *
 * Returns true on match and writes the start pointer and byte length to
 * *out_start and *out_len.
 */
static inline bool atom_echo_extract_json_delta(
    const char *json_payload,
    const char **out_start,
    size_t *out_len
) {
    if (!json_payload || !out_start || !out_len) {
        return false;
    }
    const char *delta_key = strstr(json_payload, "\"delta\"");
    if (!delta_key) {
        return false;
    }
    const char *colon = strchr(delta_key + 7, ':');
    if (!colon) {
        return false;
    }
    const char *val_start = strchr(colon + 1, '"');
    if (!val_start) {
        return false;
    }
    val_start++;
    const char *val_end = strchr(val_start, '"');
    if (!val_end) {
        return false;
    }
    *out_start = val_start;
    *out_len = (size_t)(val_end - val_start);
    return true;
}

#endif /* ATOM_ECHO_AUDIO_UTILS_H */

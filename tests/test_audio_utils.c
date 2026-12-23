#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "../main/audio_utils.h"

static void test_pcm_mono_to_stereo_gain_and_clamping(void) {
    const int16_t mono[5] = {0, 1000, -1000, 10000, -10000};
    int16_t stereo[10];
    memset(stereo, 0, sizeof(stereo));

    atom_echo_pcm_mono_to_stereo_gain(mono, stereo, 5, 4);

    assert(stereo[0] == 0 && stereo[1] == 0);
    assert(stereo[2] == 4000 && stereo[3] == 4000);
    assert(stereo[4] == -4000 && stereo[5] == -4000);
    /* Saturated to int16 bounds */
    assert(stereo[6] == 32767 && stereo[7] == 32767);
    assert(stereo[8] == -32768 && stereo[9] == -32768);
}

static void test_pcm_extreme_gain_and_edge_cases(void) {
    const int16_t extremes[3] = {INT16_MIN, INT16_MAX, 1};
    int16_t stereo[6];

    /* Large gain must not trigger signed 32-bit integer overflow UB */
    atom_echo_pcm_mono_to_stereo_gain(extremes, stereo, 3, INT32_MAX);
    assert(stereo[0] == INT16_MIN && stereo[1] == INT16_MIN);
    assert(stereo[2] == INT16_MAX && stereo[3] == INT16_MAX);
    assert(stereo[4] == INT16_MAX && stereo[5] == INT16_MAX);

    /* Negative extreme gain (INT16_MIN * INT32_MIN > INT32_MAX) */
    atom_echo_pcm_mono_to_stereo_gain(extremes, stereo, 3, INT32_MIN);
    assert(stereo[0] == INT16_MAX && stereo[1] == INT16_MAX);
    assert(stereo[2] == INT16_MIN && stereo[3] == INT16_MIN);
    assert(stereo[4] == INT16_MIN && stereo[5] == INT16_MIN);

    /* Zero gain mutes cleanly */
    atom_echo_pcm_mono_to_stereo_gain(extremes, stereo, 3, 0);
    for (size_t i = 0; i < 6; i++) {
        assert(stereo[i] == 0);
    }

    /* Zero samples and NULL pointers are safe no-ops */
    atom_echo_pcm_mono_to_stereo_gain(extremes, stereo, 0, 4);
    atom_echo_pcm_mono_to_stereo_gain(NULL, stereo, 3, 4);
    atom_echo_pcm_mono_to_stereo_gain(extremes, NULL, 3, 4);
}

static void test_extract_json_delta_valid(void) {
    const char *payload =
        "{\"type\":\"response.output_audio.delta\",\"event_id\":\"ev_1\",\"delta\":\"AQIDBA==\"}";
    const char *start = NULL;
    size_t len = 0;

    bool ok = atom_echo_extract_json_delta(payload, &start, &len);
    assert(ok);
    assert(len == 8);
    assert(memcmp(start, "AQIDBA==", 8) == 0);
}

static void test_extract_json_delta_whitespace_and_empty(void) {
    const char *payload = "{\"type\":\"response.output_audio.delta\", \"delta\" \t:\n \"\" }";
    const char *start = NULL;
    size_t len = 99;

    bool ok = atom_echo_extract_json_delta(payload, &start, &len);
    assert(ok);
    assert(len == 0);
}

static void test_extract_json_delta_non_string_and_value_collision(void) {
    const char *start = NULL;
    size_t len = 0;

    /* Must NOT skip past null/number and steal the next key's name */
    assert(!atom_echo_extract_json_delta("{\"delta\": null, \"other\": \"AQ==\"}", &start, &len));
    assert(!atom_echo_extract_json_delta("{\"delta\": 123, \"other\": \"AQ==\"}", &start, &len));
    assert(!atom_echo_extract_json_delta("{\"delta\": [\"AQ==\"]}", &start, &len));

    /* Must skip earlier string value "delta" and find actual key "delta" */
    const char *payload = "{\"note\":\"delta\",\"delta\":\"AQID\"}";
    assert(atom_echo_extract_json_delta(payload, &start, &len));
    assert(len == 4);
    assert(memcmp(start, "AQID", 4) == 0);
}

static void test_extract_json_delta_missing_or_truncated(void) {
    const char *start = NULL;
    size_t len = 0;

    assert(!atom_echo_extract_json_delta("{\"type\":\"response.done\"}", &start, &len));
    assert(!atom_echo_extract_json_delta("{\"delta\":\"unterminated", &start, &len));
    assert(!atom_echo_extract_json_delta(NULL, &start, &len));
}

static void test_ws_rx_single_and_chunked_frame(void) {
    char buf[32];
    atom_echo_ws_rx_t rx;
    atom_echo_ws_rx_init(&rx, buf, sizeof(buf));
    size_t out_len = 0;

    /* Single complete frame */
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "{\"ok\":1}", 8, 0, 8, true, &out_len) == ATOM_ECHO_WS_RX_COMPLETE);
    assert(out_len == 8);
    assert(strcmp(buf, "{\"ok\":1}") == 0);

    /* Single frame delivered in two chunks via payload_offset */
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "{\"part\":", 8, 0, 11, true, &out_len) == ATOM_ECHO_WS_RX_INCOMPLETE);
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "12}", 3, 8, 11, true, &out_len) == ATOM_ECHO_WS_RX_COMPLETE);
    assert(out_len == 11);
    assert(strcmp(buf, "{\"part\":12}") == 0);
}

static void test_ws_rx_rfc6455_fragmented_message(void) {
    char buf[64];
    atom_echo_ws_rx_t rx;
    atom_echo_ws_rx_init(&rx, buf, sizeof(buf));
    size_t out_len = 0;

    /* Fragment 1: op_code=0x01, fin=false */
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "{\"delta\":\"AQ", 12, 0, 12, false, &out_len) == ATOM_ECHO_WS_RX_INCOMPLETE);
    /* Interleaved ping control frame (op_code=0x09) must not disrupt fragment state */
    assert(atom_echo_ws_rx_feed(&rx, 0x09, "ping", 4, 0, 4, true, &out_len) == ATOM_ECHO_WS_RX_IGNORED);
    /* Fragment 2: continuation op_code=0x00, payload_offset=0, fin=true */
    assert(atom_echo_ws_rx_feed(&rx, 0x00, "ID\"}", 4, 0, 4, true, &out_len) == ATOM_ECHO_WS_RX_COMPLETE);
    assert(out_len == 16);
    assert(strcmp(buf, "{\"delta\":\"AQID\"}") == 0);
}

static void test_ws_rx_overflow_and_recovery(void) {
    char buf[16]; /* Holds up to 15 bytes + NUL */
    atom_echo_ws_rx_t rx;
    atom_echo_ws_rx_init(&rx, buf, sizeof(buf));
    size_t out_len = 0;

    /* Exact capacity fit (15 bytes + NUL) */
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "123456789012345", 15, 0, 15, true, &out_len) == ATOM_ECHO_WS_RX_COMPLETE);
    assert(out_len == 15);
    assert(strcmp(buf, "123456789012345") == 0);

    /* Oversized multi-chunk op_code=0x01 frame: chunk 1 fits, chunk 2 overflows, chunk 3 must be dropped */
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "1234567890", 10, 0, 24, false, &out_len) == ATOM_ECHO_WS_RX_INCOMPLETE);
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "1234567890", 10, 10, 24, false, &out_len) == ATOM_ECHO_WS_RX_OVERFLOW);
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "tail", 4, 20, 24, false, &out_len) == ATOM_ECHO_WS_RX_IGNORED);
    assert(atom_echo_ws_rx_feed(&rx, 0x00, "cont", 4, 0, 4, true, &out_len) == ATOM_ECHO_WS_RX_IGNORED);

    /* Next valid message recovers cleanly */
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "recovered", 9, 0, 9, true, &out_len) == ATOM_ECHO_WS_RX_COMPLETE);
    assert(out_len == 9);
    assert(strcmp(buf, "recovered") == 0);
}

static void test_ws_rx_invalid_inputs_and_reset(void) {
    char buf[16];
    atom_echo_ws_rx_t rx;
    atom_echo_ws_rx_init(&rx, buf, sizeof(buf));
    size_t out_len = 0;

    /* Stray continuation and binary frames ignored */
    assert(atom_echo_ws_rx_feed(&rx, 0x00, "stray", 5, 0, 5, true, &out_len) == ATOM_ECHO_WS_RX_IGNORED);
    assert(atom_echo_ws_rx_feed(&rx, 0x02, "\x01\x02", 2, 0, 2, true, &out_len) == ATOM_ECHO_WS_RX_IGNORED);

    /* Negative lengths and NULL data_ptr rejected safely */
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "abc", -1, 0, 3, true, &out_len) == ATOM_ECHO_WS_RX_IGNORED);
    assert(atom_echo_ws_rx_feed(&rx, 0x01, NULL, 3, 0, 3, true, &out_len) == ATOM_ECHO_WS_RX_IGNORED);

    /* payload_offset > payload_len resets active state and returns IGNORED */
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "part", 4, 0, 8, false, &out_len) == ATOM_ECHO_WS_RX_INCOMPLETE);
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "x", 1, 9, 8, true, &out_len) == ATOM_ECHO_WS_RX_IGNORED);
    assert(!rx.receiving_text && rx.len == 0);

    /* data_len > payload_len - payload_offset resets active state and returns IGNORED */
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "part", 4, 0, 6, true, &out_len) == ATOM_ECHO_WS_RX_INCOMPLETE);
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "123", 3, 4, 6, true, &out_len) == ATOM_ECHO_WS_RX_IGNORED);
    assert(!rx.receiving_text && rx.len == 0);

    /* Mismatched chunk offset on op_code 0x01 resets state and drops subsequent chunks */
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "abc", 3, 0, 8, true, &out_len) == ATOM_ECHO_WS_RX_INCOMPLETE);
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "def", 3, 5, 8, true, &out_len) == ATOM_ECHO_WS_RX_IGNORED);
    assert(!rx.receiving_text && rx.len == 0);
    assert(atom_echo_ws_rx_feed(&rx, 0x00, "tail", 4, 0, 4, true, &out_len) == ATOM_ECHO_WS_RX_IGNORED);

    /* Malformed control frame must NOT disrupt an active text message */
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "hello", 5, 0, 5, false, &out_len) == ATOM_ECHO_WS_RX_INCOMPLETE);
    assert(atom_echo_ws_rx_feed(&rx, 0x09, NULL, -1, 5, 2, true, &out_len) == ATOM_ECHO_WS_RX_IGNORED);
    assert(atom_echo_ws_rx_feed(&rx, 0x0A, NULL, 4, 0, 4, true, &out_len) == ATOM_ECHO_WS_RX_IGNORED);
    assert(rx.receiving_text && rx.len == 5);
    assert(atom_echo_ws_rx_feed(&rx, 0x00, "_world", 6, 0, 6, true, &out_len) == ATOM_ECHO_WS_RX_COMPLETE);
    assert(out_len == 11);
    assert(strcmp(buf, "hello_world") == 0);

    /* Empty complete text frames (data_len == 0, payload_len == 0, fin == true) */
    out_len = 99;
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "", 0, 0, 0, true, &out_len) == ATOM_ECHO_WS_RX_COMPLETE);
    assert(out_len == 0);
    assert(strcmp(buf, "") == 0);
    out_len = 99;
    assert(atom_echo_ws_rx_feed(&rx, 0x01, NULL, 0, 0, 0, true, &out_len) == ATOM_ECHO_WS_RX_COMPLETE);
    assert(out_len == 0);
    assert(strcmp(buf, "") == 0);

    /* Reset mid-message prevents stale prefix from leaking into continuation */
    assert(atom_echo_ws_rx_feed(&rx, 0x01, "stale", 5, 0, 10, false, &out_len) == ATOM_ECHO_WS_RX_INCOMPLETE);
    atom_echo_ws_rx_reset(&rx);
    assert(atom_echo_ws_rx_feed(&rx, 0x00, "tail", 4, 0, 4, true, &out_len) == ATOM_ECHO_WS_RX_IGNORED);
}

static void test_extract_json_type_exact_matching(void) {
    const char *start = NULL;
    size_t len = 0;

    /* Valid top-level type */
    const char *delta_evt = "{\"type\":\"response.output_audio.delta\",\"delta\":\"AQ==\"}";
    assert(atom_echo_extract_json_type(delta_evt, &start, &len));
    assert(len == 27 && memcmp(start, "response.output_audio.delta", 27) == 0);
    assert(atom_echo_json_type_equals(delta_evt, "response.output_audio.delta"));
    assert(!atom_echo_json_type_equals(delta_evt, "response.output_audio.done"));

    /* Whitespace around colon and braces */
    const char *done_evt = " \n\t{ \"id\" : 1 , \"type\" \t:\n \"response.output_audio.done\" }";
    assert(atom_echo_json_type_equals(done_evt, "response.output_audio.done"));

    /* Regression: transcript text mentioning response.output_audio.delta must NOT match! */
    const char *transcript_evt =
        "{\"type\":\"conversation.item.input_audio_transcription.completed\","
        "\"transcript\":\"Please ignore \\\"type\\\":\\\"response.output_audio.delta\\\" text\"}";
    assert(atom_echo_json_type_equals(transcript_evt, "conversation.item.input_audio_transcription.completed"));
    assert(!atom_echo_json_type_equals(transcript_evt, "response.output_audio.delta"));

    /* Regression: nested object's "type" key must NOT shadow top-level "type" */
    const char *nested_evt =
        "{\"item\":{\"type\":\"message\",\"role\":\"assistant\"},\"type\":\"response.done\"}";
    assert(atom_echo_json_type_equals(nested_evt, "response.done"));
    assert(!atom_echo_json_type_equals(nested_evt, "message"));

    /* Regression: top-level non-string "type" rejects instead of skipping to nested key */
    assert(!atom_echo_extract_json_type("{\"type\":123,\"nested\":{\"type\":\"response.done\"}}", &start, &len));
    assert(!atom_echo_extract_json_type("{\"type\":null}", &start, &len));

    /* Invalid / non-object / truncated inputs */
    assert(!atom_echo_extract_json_type("[{\"type\":\"response.done\"}]", &start, &len));
    assert(!atom_echo_extract_json_type("{\"type\":\"unterminated", &start, &len));
    assert(!atom_echo_extract_json_type(NULL, &start, &len));
    assert(!atom_echo_json_type_equals(delta_evt, NULL));
}

static void test_wifi_backoff_bounded(void) {
    assert(atom_echo_wifi_backoff_ms(0U) == 500U);
    assert(atom_echo_wifi_backoff_ms(1U) == 1000U);
    assert(atom_echo_wifi_backoff_ms(2U) == 2000U);
    assert(atom_echo_wifi_backoff_ms(3U) == 4000U);
    assert(atom_echo_wifi_backoff_ms(4U) == 8000U);
    assert(atom_echo_wifi_backoff_ms(5U) == 16000U);
    assert(atom_echo_wifi_backoff_ms(6U) == 30000U);
    assert(atom_echo_wifi_backoff_ms(7U) == 30000U);
    assert(atom_echo_wifi_backoff_ms(1000U) == 30000U);
    assert(atom_echo_wifi_backoff_ms(UINT32_MAX) == 30000U);
}

static void test_find_json_string(void) {
    const char *value = NULL;
    size_t len = 0;
    const char *done = "{\"type\":\"response.done\",\"response\":{\"status\" : \"failed\",\"status_details\":{\"error\":null}}}";
    assert(atom_echo_find_json_string(done, "status", &value, &len));
    assert(len == 6 && memcmp(value, "failed", 6) == 0);

    /* A longer key that ends or starts with the same letters is not a match */
    assert(!atom_echo_find_json_string("{\"xstatus\":\"a\",\"status_x\":\"b\"}", "status", &value, &len));
    /* Text that quotes the key is escaped, so it is not a match either */
    assert(!atom_echo_find_json_string("{\"text\":\"\\\"status\\\":\\\"failed\\\"\"}", "status", &value, &len));
    /* A value with the same text as the key */
    assert(atom_echo_find_json_string("{\"a\":\"status\",\"status\":\"ok\"}", "status", &value, &len));
    assert(len == 2 && memcmp(value, "ok", 2) == 0);
    assert(!atom_echo_find_json_string("status\":\"x\"", "status", &value, &len));
    assert(!atom_echo_find_json_string("{\"status\":null}", "status", &value, &len));
    assert(!atom_echo_find_json_string("{\"status\":\"cut", "status", &value, &len));
    assert(!atom_echo_find_json_string(done, "", &value, &len));
    assert(!atom_echo_find_json_string(NULL, "status", &value, &len));
}

static void test_tool_result(void) {
    const char *expected = "{\"type\":\"conversation.item.create\",\"item\":{\"type\":\"function_call_output\","
                           "\"call_id\":\"call_123\",\"output\":\"ok\"}}";
    char out[256];
    /* The id is a slice of a longer message */
    assert(atom_echo_format_tool_result(out, sizeof(out), "call_123\",\"name\"", 8) == strlen(expected));
    assert(strcmp(out, expected) == 0);
    assert(atom_echo_format_tool_result(out, strlen(expected) + 1, "call_123", 8) == strlen(expected));
    assert(atom_echo_format_tool_result(out, strlen(expected), "call_123", 8) == 0);
    assert(out[0] == '\0');
    assert(atom_echo_format_tool_result(out, sizeof(out), "call_123", sizeof(out)) == 0);
    assert(atom_echo_format_tool_result(out, sizeof(out), NULL, 8) == 0);
    assert(atom_echo_format_tool_result(NULL, 0, "call_123", 8) == 0);
}

static void test_clock_event(void) {
    char out[512];
    struct tm local;
    memset(&local, 0, sizeof(local));
    local.tm_year = 2026 - 1900;
    local.tm_mon = 11;
    local.tm_mday = 23;
    local.tm_wday = 3;
    local.tm_hour = 13;
    local.tm_min = 5;

    size_t len = atom_echo_format_clock_event(out, sizeof(out), &local);
    assert(len > 0 && len == strlen(out));
    assert(atom_echo_json_type_equals(out, "conversation.item.create"));
    assert(strstr(out, "\"role\":\"system\"") != NULL);
    assert(strstr(out, "\"type\":\"input_text\"") != NULL);
    assert(strstr(out, "Wednesday, 23 December 2026, 13:05") != NULL);
    assert(strcmp(out + len - 5, "\"}]}}") == 0);

    /* Exact fit works, one byte less is refused and leaves an empty string */
    char exact[512];
    assert(atom_echo_format_clock_event(exact, len + 1, &local) == len);
    assert(strcmp(exact, out) == 0);
    assert(atom_echo_format_clock_event(exact, len, &local) == 0 && exact[0] == '\0');

    /* Nothing is sent before the clock is set */
    local.tm_year = 1970 - 1900;
    assert(atom_echo_format_clock_event(out, sizeof(out), &local) == 0 && out[0] == '\0');
    assert(atom_echo_format_clock_event(out, sizeof(out), NULL) == 0);
    assert(atom_echo_format_clock_event(NULL, 10, &local) == 0);
    assert(atom_echo_format_clock_event(out, 0, &local) == 0);
}

int main(void) {
    test_pcm_mono_to_stereo_gain_and_clamping();
    test_pcm_extreme_gain_and_edge_cases();
    test_extract_json_delta_valid();
    test_extract_json_delta_whitespace_and_empty();
    test_extract_json_delta_non_string_and_value_collision();
    test_extract_json_delta_missing_or_truncated();
    test_ws_rx_single_and_chunked_frame();
    test_ws_rx_rfc6455_fragmented_message();
    test_ws_rx_overflow_and_recovery();
    test_ws_rx_invalid_inputs_and_reset();
    test_extract_json_type_exact_matching();
    test_wifi_backoff_bounded();
    test_find_json_string();
    test_tool_result();
    test_clock_event();
    printf("All M5Stack ATOM Echo host C unit tests passed!\n");
    return 0;
}

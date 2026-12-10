#include <assert.h>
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
    const char *payload = "{\"type\":\"response.output_audio.delta\", \"delta\" : \"\" }";
    const char *start = NULL;
    size_t len = 99;

    bool ok = atom_echo_extract_json_delta(payload, &start, &len);
    assert(ok);
    assert(len == 0);
}

static void test_extract_json_delta_missing_or_truncated(void) {
    const char *start = NULL;
    size_t len = 0;

    assert(!atom_echo_extract_json_delta("{\"type\":\"response.done\"}", &start, &len));
    assert(!atom_echo_extract_json_delta("{\"delta\":\"unterminated", &start, &len));
    assert(!atom_echo_extract_json_delta(NULL, &start, &len));
}

int main(void) {
    test_pcm_mono_to_stereo_gain_and_clamping();
    test_extract_json_delta_valid();
    test_extract_json_delta_whitespace_and_empty();
    test_extract_json_delta_missing_or_truncated();
    printf("All M5Stack ATOM Echo host C unit tests passed!\n");
    return 0;
}

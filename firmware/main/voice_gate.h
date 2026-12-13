#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    size_t total, speech, silence, ignore_until;
    bool heard_speech;
} voice_gate_t;
typedef enum { VOICE_GATE_CONTINUE, VOICE_GATE_SEND, VOICE_GATE_CANCEL } voice_gate_result_t;
/* All durations are measured in processed 16kHz samples, not task wall time. */
voice_gate_result_t voice_gate_step(voice_gate_t *gate, size_t samples, bool speech);

#define ECHO_REFERENCE_SAMPLES 8192
typedef struct {
    int16_t value[ECHO_REFERENCE_SAMPLES];
    int64_t tag[ECHO_REFERENCE_SAMPLES];
} echo_reference_t;
/* Actual post-volume 48kHz stereo output -> timestamped 16kHz mono reference. */
void echo_reference_write(echo_reference_t *reference, const int16_t *stereo,
                          size_t frames, int64_t first_tick);
int16_t echo_reference_sample(const echo_reference_t *reference, int64_t tick);

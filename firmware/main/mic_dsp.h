#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef struct { int32_t previous_input, previous_output; } mic_filter_t;
typedef struct { bool stable, candidate; unsigned count; } key_debounce_t;

/* INMP441's signed 24-bit word occupies the upper bits of its 32-bit slot. */
int16_t mic_filter_sample(mic_filter_t *filter, int32_t slot, unsigned gain, bool *clipped);
/* Returns true only on a debounced transition, including the release edge. */
bool key_debounce_update(key_debounce_t *key, bool pressed, unsigned threshold);

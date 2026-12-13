#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SPEAKER_RATE 48000U
typedef struct { int16_t previous; bool valid; } speaker_resampler_t;

/* PCM is mono at an Opus rate; output is 48kHz stereo, in interleaved L/R order.
 * Capacity is in stereo frames. State survives packet/chunk boundaries. */
size_t speaker_pcm_render(speaker_resampler_t *state, const int16_t *pcm, size_t count,
                          unsigned rate, unsigned volume, bool muted,
                          int16_t *stereo, size_t capacity);
bool speaker_rate_supported(unsigned rate);

#include "mic_dsp.h"
#include <limits.h>

int16_t mic_filter_sample(mic_filter_t *filter, int32_t slot, unsigned gain, bool *clipped)
{
    /* Arithmetic shift is intentional on ESP32 and the host test compiler. */
    int32_t input = slot >> 16;
    int32_t output = input - filter->previous_input +
                     (int32_t)((int64_t)filter->previous_output * 255 / 256);
    filter->previous_input = input;
    filter->previous_output = output;
    int64_t amplified = (int64_t)output * gain;
    bool saturated = amplified > INT16_MAX || amplified < INT16_MIN;
    if (clipped) *clipped = saturated;
    if (amplified > INT16_MAX) return INT16_MAX;
    if (amplified < INT16_MIN) return INT16_MIN;
    return (int16_t)amplified;
}

bool key_debounce_update(key_debounce_t *key, bool pressed, unsigned threshold)
{
    if (pressed != key->candidate) { key->candidate = pressed; key->count = 1; }
    else if (key->count < threshold) ++key->count;
    if (key->count >= threshold && key->stable != key->candidate) {
        key->stable = key->candidate;
        return true;
    }
    return false;
}

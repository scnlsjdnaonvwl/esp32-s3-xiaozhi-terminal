#include "wake_afe_guard.h"
#include <stdint.h>

bool wake_afe_buffer_fits(unsigned frames, unsigned frame_samples, unsigned rate,
                          unsigned speech_ms, unsigned delay_ms)
{
    if (!frames || frames>1024 || !frame_samples || frame_samples>4096 ||
        rate<8000 || rate>48000 || speech_ms>2000 || delay_ms>5000) return false;
    uint64_t capacity=(uint64_t)frames*frame_samples;
    uint64_t history=((uint64_t)(speech_ms+delay_ms)*rate+999)/1000;
    /* One fresh frame plus another frame of scheduling headroom. */
    return capacity>=history+2*frame_samples;
}

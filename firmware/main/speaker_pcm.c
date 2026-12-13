#include "speaker_pcm.h"

bool speaker_rate_supported(unsigned rate)
{
    return rate == 8000 || rate == 12000 || rate == 16000 || rate == 24000 || rate == 48000;
}

size_t speaker_pcm_render(speaker_resampler_t *s, const int16_t *pcm, size_t count,
                          unsigned rate, unsigned volume, bool muted,
                          int16_t *stereo, size_t capacity)
{
    if (!s || !pcm || !stereo || !count || !speaker_rate_supported(rate) || volume > 100)
        return 0;
    unsigned factor = SPEAKER_RATE / rate;
    if (count > capacity / factor) return 0;
    size_t frames = 0;
    for (size_t i = 0; i < count; ++i) {
        int32_t current = pcm[i];
        int32_t previous = s->valid ? s->previous : current;
        for (unsigned j = 1; j <= factor; ++j) {
            int32_t sample = previous + (current - previous) * (int32_t)j / (int32_t)factor;
            int16_t value = muted ? 0 : sample * (int32_t)volume / 100;
            stereo[2 * frames] = stereo[2 * frames + 1] = value;
            ++frames;
        }
        s->previous = current;
        s->valid = true;
    }
    return frames;
}

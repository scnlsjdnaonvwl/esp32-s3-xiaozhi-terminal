#include "voice_gate.h"

voice_gate_result_t voice_gate_step(voice_gate_t *gate, size_t samples, bool speech)
{
    if (!gate || !samples) return VOICE_GATE_CONTINUE;
    size_t before = gate->total;
    gate->total += samples;
    /* Avoid counting the tail of the wake phrase as the user's question. */
    size_t ignore_until = gate->ignore_until ? gate->ignore_until : 3200;
    size_t eligible = before >= ignore_until ? samples : gate->total > ignore_until ? gate->total - ignore_until : 0;
    if (speech && eligible) {
        gate->speech += eligible;
        gate->heard_speech |= gate->speech >= 2560; /* 160ms of actual speech */
        gate->silence = 0;
    } else gate->silence += samples;
    if (gate->total >= 320000) return gate->heard_speech ? VOICE_GATE_SEND : VOICE_GATE_CANCEL;
    if (gate->heard_speech && gate->silence >= 32000) return VOICE_GATE_SEND;
    if (!gate->heard_speech && gate->total >= 80000) return VOICE_GATE_CANCEL;
    return VOICE_GATE_CONTINUE;
}

void echo_reference_write(echo_reference_t *reference, const int16_t *stereo,
                          size_t frames, int64_t first_tick)
{
    if (!reference || !stereo || first_tick < 0) return;
    for (size_t i = 0; i + 2 < frames; i += 3) {
        int32_t sum = stereo[2*i] + stereo[2*(i+1)] + stereo[2*(i+2)];
        int64_t tick = first_tick + (int64_t)(i/3);
        size_t slot = (uint64_t)tick % ECHO_REFERENCE_SAMPLES;
        reference->value[slot] = (int16_t)(sum / 3);
        reference->tag[slot] = tick + 1; /* zero-filled buffer means no sample */
    }
}

int16_t echo_reference_sample(const echo_reference_t *reference, int64_t tick)
{
    if (!reference || tick < 0) return 0;
    size_t slot = (uint64_t)tick % ECHO_REFERENCE_SAMPLES;
    return reference->tag[slot] == tick + 1 ? reference->value[slot] : 0;
}

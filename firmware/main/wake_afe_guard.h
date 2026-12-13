#pragma once
#include <stdbool.h>
/* Single-microphone AFE ring must fit VAD history and new output frames. */
bool wake_afe_buffer_fits(unsigned frames, unsigned frame_samples, unsigned rate,
                          unsigned speech_ms, unsigned delay_ms);

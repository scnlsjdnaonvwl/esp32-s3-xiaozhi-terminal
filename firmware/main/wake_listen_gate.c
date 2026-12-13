#include "wake_listen_gate.h"

bool wake_listen_gate_open(wake_listen_gate_t *gate, int64_t now_us,
                          bool chat_busy, bool speaker_busy, bool recording)
{
    if (!gate) return false;
    if (speaker_busy || (chat_busy && !recording)) {
        gate->resume_after_us=now_us+WAKE_REPLY_GUARD_US;
        return false;
    }
    if (recording) return true;
    return now_us>=gate->resume_after_us;
}

#pragma once
#include <stdbool.h>
#include <stdint.h>
#define WAKE_REPLY_GUARD_US 800000
typedef struct { int64_t resume_after_us; } wake_listen_gate_t;
/* Own question recording stays open; replies and playback always win. */
bool wake_listen_gate_open(wake_listen_gate_t *gate, int64_t now_us,
                          bool chat_busy, bool speaker_busy, bool recording);

#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum { DIALOG_IDLE, DIALOG_INPUT, DIALOG_WAIT_REPLY, DIALOG_REPLY, DIALOG_DRAIN } dialog_stage_t;
typedef enum { DIALOG_OK, DIALOG_WAIT_TIMEOUT, DIALOG_REPLY_STALLED, DIALOG_PLAYBACK_STALLED } dialog_health_t;
typedef struct {
    dialog_stage_t stage;
    int64_t started_us, progress_us;
    int64_t tool_allowance_us, tool_active_until_us;
    uint64_t output_frames;
} dialog_guard_t;

void dialog_guard_input(dialog_guard_t *g, int64_t now);
void dialog_guard_wait(dialog_guard_t *g, int64_t now);
void dialog_guard_reply(dialog_guard_t *g, int64_t now);
void dialog_guard_progress(dialog_guard_t *g, int64_t now);
void dialog_guard_tool_done(dialog_guard_t *g, int64_t elapsed_us);
/* Accepted asynchronous tool work; bounded by the shared 45-second allowance. */
void dialog_guard_tool_start(dialog_guard_t *g, int64_t now, int64_t budget_us);
void dialog_guard_drain(dialog_guard_t *g, int64_t now, uint64_t frames);
dialog_health_t dialog_guard_check(dialog_guard_t *g, int64_t now, uint64_t frames);
const char *dialog_guard_stage_name(dialog_stage_t stage);

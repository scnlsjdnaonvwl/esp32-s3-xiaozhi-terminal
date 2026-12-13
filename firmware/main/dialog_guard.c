#include "dialog_guard.h"

void dialog_guard_input(dialog_guard_t *g, int64_t now)
{
    *g = (dialog_guard_t){ .stage = DIALOG_INPUT, .started_us = now, .progress_us = now };
}

void dialog_guard_wait(dialog_guard_t *g, int64_t now)
{
    *g = (dialog_guard_t){ .stage = DIALOG_WAIT_REPLY, .started_us = now, .progress_us = now };
}

void dialog_guard_reply(dialog_guard_t *g, int64_t now)
{
    /* Duplicate start messages must not reset the speaker queue or this clock. */
    if (g->stage == DIALOG_WAIT_REPLY) {
        g->stage = DIALOG_REPLY;
        g->started_us = g->progress_us = now;
    }
}

void dialog_guard_progress(dialog_guard_t *g, int64_t now)
{
    if (g->stage == DIALOG_REPLY) g->progress_us = now;
}

void dialog_guard_tool_done(dialog_guard_t *g, int64_t elapsed_us)
{
    /* Actual camera/tool execution can legitimately take tens of seconds.
     * Give a bounded allowance only for tools/call, never initialize or ping. */
    if (g->stage != DIALOG_WAIT_REPLY || elapsed_us <= 0) return;
    int64_t remaining = 45000000 - g->tool_allowance_us;
    if (elapsed_us > remaining) elapsed_us = remaining;
    g->tool_allowance_us += elapsed_us;
    g->started_us += elapsed_us;
}

void dialog_guard_drain(dialog_guard_t *g, int64_t now, uint64_t frames)
{
    if (g->stage == DIALOG_WAIT_REPLY || g->stage == DIALOG_REPLY)
        *g = (dialog_guard_t){ .stage = DIALOG_DRAIN, .started_us = now,
                              .progress_us = now, .output_frames = frames };
}

void dialog_guard_tool_start(dialog_guard_t *g, int64_t now, int64_t budget_us)
{
    if ((g->stage != DIALOG_WAIT_REPLY && g->stage != DIALOG_REPLY) || budget_us <= 0) return;
    int64_t remaining = 45000000 - g->tool_allowance_us;
    if (budget_us > remaining) budget_us = remaining;
    if (budget_us <= 0) return;
    g->tool_allowance_us += budget_us;
    if (g->stage == DIALOG_WAIT_REPLY) g->started_us += budget_us;
    /* A spoken preamble can arrive before capture finishes. Subsequent audio
     * progress must not erase the allowance for the pending external tool. */
    g->tool_active_until_us = now + budget_us;
}

dialog_health_t dialog_guard_check(dialog_guard_t *g, int64_t now, uint64_t frames)
{
    /* STT, keepalives, MCP ping and dropped/stale audio cannot extend WAIT. */
    if (g->stage == DIALOG_WAIT_REPLY && now - g->started_us >= 30000000)
        return DIALOG_WAIT_TIMEOUT;
    int64_t reply_progress = g->progress_us > g->tool_active_until_us ? g->progress_us : g->tool_active_until_us;
    if (g->stage == DIALOG_REPLY && now - reply_progress >= 15000000)
        return DIALOG_REPLY_STALLED;
    if (g->stage == DIALOG_DRAIN) {
        if (frames != g->output_frames) { g->output_frames = frames; g->progress_us = now; }
        if (now - g->progress_us >= 4000000) return DIALOG_PLAYBACK_STALLED;
    }
    return DIALOG_OK;
}

const char *dialog_guard_stage_name(dialog_stage_t stage)
{
    switch (stage) {
    case DIALOG_INPUT: return "input";
    case DIALOG_WAIT_REPLY: return "wait_reply";
    case DIALOG_REPLY: return "reply";
    case DIALOG_DRAIN: return "drain";
    default: return "idle";
    }
}

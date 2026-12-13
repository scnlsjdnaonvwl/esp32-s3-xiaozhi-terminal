#include "wake_session.h"

void wake_session_end(wake_session_t *session)
{
    if (!session) return;
    unsigned epoch = session->epoch + 1;
    *session = (wake_session_t){.epoch = epoch};
}

void wake_session_turn_started(wake_session_t *session)
{
    if (!session) return;
    unsigned epoch = session->epoch + 1;
    *session = (wake_session_t){.active = true, .awaiting_reply = true, .epoch = epoch};
}

void wake_session_reply_finished(wake_session_t *session)
{
    if (!session || !session->active) return;
    session->awaiting_reply = session->pending = false;
    session->idle_until_us = session->pending_until_us = 0;
    session->speech_samples = 0;
}

wake_session_action_t wake_session_step(wake_session_t *session, int64_t now_us,
                                       bool listening, bool speech, size_t samples)
{
    if (!session || !session->active || session->awaiting_reply) return WAKE_SESSION_WAIT;
    if (!listening) {
        /* Reply gaps, speaker DMA tails and the acoustic guard are not idle
           conversation time. Queued starts cannot survive new playback. */
        if (session->pending) { session->pending = false; ++session->epoch; }
        session->idle_until_us = 0;
        session->speech_samples = 0;
        return WAKE_SESSION_WAIT;
    }
    if (session->pending) {
        if (now_us < session->pending_until_us) return WAKE_SESSION_WAIT;
        wake_session_end(session);
        return WAKE_SESSION_EXPIRED;
    }
    if (!session->idle_until_us) session->idle_until_us = now_us + WAKE_SESSION_IDLE_US;
    if (now_us >= session->idle_until_us) {
        wake_session_end(session);
        return WAKE_SESSION_EXPIRED;
    }
    if (speech) session->speech_samples += samples;
    else session->speech_samples = 0;
    if (session->speech_samples < WAKE_SESSION_SPEECH_SAMPLES) return WAKE_SESSION_WAIT;
    session->pending = true;
    session->pending_until_us = now_us + WAKE_SESSION_REQUEST_US;
    return WAKE_SESSION_START;
}

bool wake_session_request_valid(const wake_session_t *session, unsigned epoch, int64_t now_us)
{
    return session && session->active && !session->awaiting_reply && session->pending &&
           session->epoch == epoch && now_us < session->pending_until_us;
}

void wake_session_request_failed(wake_session_t *session)
{
    if (!session) return;
    session->pending = false;
    session->speech_samples = 0;
}

#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WAKE_SESSION_IDLE_US 15000000LL
#define WAKE_SESSION_REQUEST_US 3000000LL
#define WAKE_SESSION_SPEECH_SAMPLES 1024 /* 64 ms after AFE confirms speech */

typedef struct {
    bool active, awaiting_reply, pending;
    unsigned epoch;
    size_t speech_samples;
    int64_t idle_until_us, pending_until_us;
} wake_session_t;
typedef enum { WAKE_SESSION_WAIT, WAKE_SESSION_START, WAKE_SESSION_EXPIRED } wake_session_action_t;

/* Caller serializes these operations with the existing wake mutex. */
void wake_session_end(wake_session_t *session);
void wake_session_turn_started(wake_session_t *session);
void wake_session_reply_finished(wake_session_t *session);
wake_session_action_t wake_session_step(wake_session_t *session, int64_t now_us,
                                       bool listening, bool speech, size_t samples);
bool wake_session_request_valid(const wake_session_t *session, unsigned epoch, int64_t now_us);
void wake_session_request_failed(wake_session_t *session);

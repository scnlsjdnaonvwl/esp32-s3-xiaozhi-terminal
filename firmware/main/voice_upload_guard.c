#include "voice_upload_guard.h"

void voice_upload_guard_start(voice_upload_guard_t *guard, int64_t now_us)
{
    if (guard) *guard = (voice_upload_guard_t){.requested=true, .started_us=now_us,
                                             .last_sent_us=now_us};
}
void voice_upload_guard_connected(voice_upload_guard_t *guard, int64_t now_us)
{
    if (!guard) return;
    guard->connected=true;
    guard->connected_us=guard->last_sent_us=now_us;
}
void voice_upload_guard_sent(voice_upload_guard_t *guard, int64_t now_us)
{
    if (guard) guard->last_sent_us=now_us;
}
voice_upload_health_t voice_upload_guard_check(const voice_upload_guard_t *guard,
    int64_t now_us, size_t pending_samples, bool recording)
{
    if (!guard || !guard->requested) return VOICE_UPLOAD_HEALTHY;
    if (now_us-guard->started_us >= VOICE_UPLOAD_TOTAL_US) return VOICE_UPLOAD_TOTAL_TIMEOUT;
    if (!guard->connected) return now_us-guard->started_us >= VOICE_UPLOAD_CONNECT_US
        ? VOICE_UPLOAD_CONNECT_TIMEOUT : VOICE_UPLOAD_HEALTHY;
    if ((pending_samples || recording) && now_us-guard->last_sent_us >= VOICE_UPLOAD_PROGRESS_US)
        return VOICE_UPLOAD_STALLED;
    /* TLS startup can temporarily buffer several seconds. Allow three seconds
       to drain that prefix at full speed before enforcing the live backlog. */
    if (now_us-guard->connected_us >= VOICE_UPLOAD_CATCHUP_US &&
        pending_samples > VOICE_UPLOAD_MAX_PENDING_SAMPLES) return VOICE_UPLOAD_BACKLOG;
    return VOICE_UPLOAD_HEALTHY;
}

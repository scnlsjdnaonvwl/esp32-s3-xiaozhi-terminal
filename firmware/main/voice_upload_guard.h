#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VOICE_UPLOAD_CONNECT_US 15000000LL
#define VOICE_UPLOAD_PROGRESS_US 8000000LL
#define VOICE_UPLOAD_TOTAL_US 30000000LL
#define VOICE_UPLOAD_CATCHUP_US 3000000LL
#define VOICE_UPLOAD_MAX_PENDING_SAMPLES (3 * 16000)

typedef struct {
    bool requested, connected;
    int64_t started_us, connected_us, last_sent_us;
} voice_upload_guard_t;
typedef enum {
    VOICE_UPLOAD_HEALTHY, VOICE_UPLOAD_CONNECT_TIMEOUT,
    VOICE_UPLOAD_STALLED, VOICE_UPLOAD_BACKLOG, VOICE_UPLOAD_TOTAL_TIMEOUT
} voice_upload_health_t;
void voice_upload_guard_start(voice_upload_guard_t *guard, int64_t now_us);
void voice_upload_guard_connected(voice_upload_guard_t *guard, int64_t now_us);
void voice_upload_guard_sent(voice_upload_guard_t *guard, int64_t now_us);
voice_upload_health_t voice_upload_guard_check(const voice_upload_guard_t *guard,
    int64_t now_us, size_t pending_samples, bool recording);

#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "cJSON.h"

esp_err_t wake_voice_init(void);
/* Only the existing internal-RAM chat worker may call model/AFE initialization. */
esp_err_t wake_voice_initialize_on_internal_task(void);
esp_err_t wake_voice_set_enabled(bool enabled);
esp_err_t wake_voice_toggle(void);
bool wake_voice_enabled(void);
/* False while a reply/any speaker audio is pending, playing or settling. */
bool wake_voice_listening(void);
/* Copies input into bounded RAM queues, never blocks the microphone for inference. */
void wake_voice_feed(const int16_t *mono, size_t samples, int64_t block_end_us);
void wake_voice_reference(const int16_t *stereo, size_t frames, int64_t written_at_us);
void wake_voice_seed_recording(bool followup);
unsigned wake_voice_auto_request_token(bool followup);
bool wake_voice_auto_request_valid(bool followup, unsigned token);
void wake_voice_auto_request_failed(bool followup, unsigned token);
void wake_voice_auto_started(bool followup);
void wake_voice_reply_finished(void);
void wake_voice_end_conversation(void);
void wake_voice_add_state(cJSON *root);

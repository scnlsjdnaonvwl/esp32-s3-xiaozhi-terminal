#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t xiaozhi_chat_start(void);
/* Priority job: stops old speech, fences old socket events, starts auto capture. */
esp_err_t xiaozhi_chat_wake_voice(void);
esp_err_t xiaozhi_chat_continue_voice(void);
esp_err_t xiaozhi_chat_schedule_wake_init(void);
void xiaozhi_chat_wifi(bool connected);
/* Returned JSON is owned by the caller; release with free(). No service token. */
char *xiaozhi_chat_state_json(void);
esp_err_t xiaozhi_chat_submit(const char *message);
esp_err_t xiaozhi_chat_action(const char *action);
/* Cancels any phase, including cloud wait; handled before the normal FIFO. */
void xiaozhi_chat_cancel_turn(void);
/* Local tone is reserved under the same lock as a new voice/text question. */
esp_err_t xiaozhi_chat_test_speaker(void);
/* Reserve one turn while PTT captures; submit transfers PCM ownership on success. */
esp_err_t xiaozhi_chat_begin_voice(bool automatic, bool *streaming);
esp_err_t xiaozhi_chat_stream_start(void);
void xiaozhi_chat_stream_progress(void);
esp_err_t xiaozhi_chat_submit_voice(int16_t *pcm, size_t samples);
void xiaozhi_chat_cancel_voice(const char *hint);
void xiaozhi_chat_flags(bool *wifi, bool *busy, bool *answering);
/* An accepted LAN photo gets bounded tool time; polling cannot keep a turn alive. */
void xiaozhi_chat_mail_photo_started(void);

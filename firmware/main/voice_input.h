#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "local_speech.h"
#include "cJSON.h"

#define VOICE_RATE 16000
#define VOICE_MAX_SECONDS 20
esp_err_t voice_input_init(void);
/* No clocks are driven until the carrier's powered MCP23017 is detected. */
void voice_input_power(bool present);
esp_err_t voice_input_record(bool start);
esp_err_t voice_input_record_auto(void);
esp_err_t voice_input_record_followup(void);
/* The chat worker reads complete 60 ms frames while I2S continues filling PSRAM. */
size_t voice_input_stream_read(int16_t *frame, size_t capacity, bool *done, bool *cancelled);
typedef struct { size_t captured, consumed; bool recording, done, cancelled; } voice_stream_status_t;
void voice_input_stream_status(voice_stream_status_t *status);
void voice_input_stream_release(void);
bool voice_input_auto_recording(void);
void voice_input_auto_feed(const int16_t *pcm, size_t samples, bool speech);
/* Pre-roll priming is serialized before live AFE samples are accepted. */
void voice_input_auto_seed(const int16_t *pcm, size_t samples, bool speech);
void voice_input_cancel(void);
void voice_input_toggle_mute(void);
bool voice_input_recording(void);
bool voice_input_muted(void);
void voice_input_add_state(cJSON *root);
/* Called by the existing 32KiB chat worker, never the small capture task. */
esp_err_t voice_input_send_pcm(const int16_t *pcm, size_t samples,
                             local_speech_packet_fn send, void *context, unsigned *frames);

#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
typedef esp_err_t (*local_speech_packet_fn)(const uint8_t *data,size_t bytes,void *context);
/* Chinese UTF-8 -> mono 16kHz / 60ms Opus. Synthesized locally, no audio pins. */
esp_err_t local_speech_send(const char *text,local_speech_packet_fn send,void *context,unsigned *frames);
unsigned local_speech_last_stage(void);

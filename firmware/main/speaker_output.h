#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"
#include "esp_err.h"

esp_err_t speaker_output_init(void);
void speaker_output_power(bool present);
esp_err_t speaker_output_begin(unsigned rate, unsigned frame_ms);
esp_err_t speaker_output_push(const uint8_t *opus, size_t size);
void speaker_output_end(void);
void speaker_output_cancel(void);
bool speaker_output_busy(void);
bool speaker_output_playing(void);
bool speaker_output_succeeded(void);
uint64_t speaker_output_progress(void);
void speaker_output_adjust_volume(int delta);
esp_err_t speaker_output_set_volume(unsigned volume);
void speaker_output_toggle_mute(void);
esp_err_t speaker_output_test(void);
void speaker_output_add_state(cJSON *root);

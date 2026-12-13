#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "rgb_effect.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool on;
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint8_t brightness; /* 0..100 percent. */
    uint32_t boot_presses;
    uint32_t web_changes;
    uint32_t ai_changes;
} rgb_state_t;

enum {
    RGB_UPDATE_POWER = 1U << 0,
    RGB_UPDATE_COLOR = 1U << 1,
    RGB_UPDATE_BRIGHTNESS = 1U << 2,
    RGB_UPDATE_ALL = RGB_UPDATE_POWER | RGB_UPDATE_COLOR | RGB_UPDATE_BRIGHTNESS,
};

/* Call once before starting callers; starts off, white RGB, brightness 15%. */
esp_err_t rgb_control_init(void);

/* Set user controls only. Caller counters are ignored; success counts as WEB. */
esp_err_t rgb_control_set(const rgb_state_t *state);
/* Atomically update selected controls while preserving the others. AI and web
 * changes are counted separately. An AI power-on restores 15% if brightness was 0. */
esp_err_t rgb_control_update(const rgb_state_t *state, unsigned fields, bool from_ai);
bool rgb_control_ready(void);

/* Red -> green -> blue -> yellow -> cyan -> purple -> white -> off. */
esp_err_t rgb_control_next(bool from_boot);

/* Copy the state under the mutex. A NULL output pointer is ignored. */
void rgb_control_get(rgb_state_t *out);

typedef struct {
    bool active;
    rgb_effect_config_t config;
    uint64_t elapsed_ms;
    esp_err_t last_error;
} rgb_effect_status_t;
/* Runs from the existing 20 ms app loop; never creates a task/timer or allocates. */
void rgb_control_poll(void);
esp_err_t rgb_control_effect_start(const rgb_effect_config_t *config, bool from_ai);
/* off=false freezes the last displayed color. off=true switches off. */
esp_err_t rgb_control_effect_stop(bool off, bool from_ai);
void rgb_control_effect_get(rgb_effect_status_t *out);

#ifdef __cplusplus
}
#endif

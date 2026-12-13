#pragma once
#include <stdbool.h>
#include <stdint.h>

#define RGB_EFFECT_MAX_COLORS 8
typedef enum {
    RGB_EFFECT_STATIC, RGB_EFFECT_RAINBOW, RGB_EFFECT_CYCLE,
    RGB_EFFECT_FADE, RGB_EFFECT_BREATHE, RGB_EFFECT_BLINK,
    RGB_EFFECT_COUNT
} rgb_effect_mode_t;
typedef struct { uint8_t r, g, b; } rgb_color_t;
typedef struct {
    rgb_effect_mode_t mode;
    uint32_t period_ms; /* cycle/fade: per color; all others: full cycle. */
    uint32_t duration_seconds; /* 0: unlimited. Earliest limit wins. */
    uint32_t repetitions; /* 0: unlimited; cycle/fade repeat entire palette. */
    uint8_t brightness, duty_percent, color_count;
    bool end_off;
    rgb_color_t colors[RGB_EFFECT_MAX_COLORS];
} rgb_effect_config_t;

const char *rgb_effect_name(rgb_effect_mode_t mode);
bool rgb_effect_mode_parse(const char *name, rgb_effect_mode_t *out);
bool rgb_effect_valid(const rgb_effect_config_t *config);
/* Pure integer renderer: no heap, RTOS or I/O. Color excludes brightness scale.
 * Returns false once the configured duration/repetition limit is reached. */
bool rgb_effect_render(const rgb_effect_config_t *config, uint64_t elapsed_ms,
                       rgb_color_t *color);

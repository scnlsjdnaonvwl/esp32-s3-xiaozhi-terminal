#include "rgb_effect.h"
#include <stddef.h>
#include <string.h>

static const char *const names[RGB_EFFECT_COUNT] = {
    "static", "rainbow", "cycle", "fade", "breathe", "blink"
};
const char *rgb_effect_name(rgb_effect_mode_t mode)
{
    return (unsigned)mode < RGB_EFFECT_COUNT ? names[mode] : "static";
}
bool rgb_effect_mode_parse(const char *name, rgb_effect_mode_t *out)
{
    if (!name || !out) return false;
    for (unsigned i = 0; i < RGB_EFFECT_COUNT; ++i) {
        if (!strcmp(name, names[i])) { *out = (rgb_effect_mode_t)i; return true; }
    }
    return false;
}
bool rgb_effect_valid(const rgb_effect_config_t *c)
{
    return c && (unsigned)c->mode < RGB_EFFECT_COUNT && c->period_ms >= 100 &&
        c->period_ms <= 60000 && c->duration_seconds <= 86400 && c->repetitions <= 10000 &&
        c->brightness <= 100 && c->duty_percent >= 1 && c->duty_percent <= 99 &&
        c->color_count >= 1 && c->color_count <= RGB_EFFECT_MAX_COLORS;
}
static uint8_t mix(uint8_t a, uint8_t b, uint32_t position, uint32_t length)
{
    return (uint8_t)(((uint32_t)a * (length - position) + (uint32_t)b * position + length / 2) / length);
}
bool rgb_effect_render(const rgb_effect_config_t *c, uint64_t elapsed, rgb_color_t *out)
{
    if (!out || !rgb_effect_valid(c)) return false;
    uint64_t cycle = c->period_ms;
    if (c->mode == RGB_EFFECT_CYCLE || c->mode == RGB_EFFECT_FADE)
        cycle *= c->color_count;
    if ((c->duration_seconds && elapsed >= (uint64_t)c->duration_seconds * 1000) ||
        (c->repetitions && elapsed >= cycle * c->repetitions)) return false;
    *out = c->colors[0];
    uint32_t phase = elapsed % c->period_ms;
    if (c->mode == RGB_EFFECT_RAINBOW) {
        static const rgb_color_t wheel[] = {
            {255,0,0}, {255,255,0}, {0,255,0}, {0,255,255}, {0,0,255}, {255,0,255}
        };
        uint32_t hue = phase * 1536U / c->period_ms;
        unsigned i = hue / 256, j = (i + 1) % 6;
        out->r = mix(wheel[i].r, wheel[j].r, hue % 256, 256);
        out->g = mix(wheel[i].g, wheel[j].g, hue % 256, 256);
        out->b = mix(wheel[i].b, wheel[j].b, hue % 256, 256);
    } else if (c->mode == RGB_EFFECT_CYCLE || c->mode == RGB_EFFECT_FADE) {
        unsigned i = (elapsed / c->period_ms) % c->color_count;
        *out = c->colors[i];
        if (c->mode == RGB_EFFECT_FADE) {
            rgb_color_t next = c->colors[(i + 1) % c->color_count];
            out->r = mix(out->r, next.r, phase, c->period_ms);
            out->g = mix(out->g, next.g, phase, c->period_ms);
            out->b = mix(out->b, next.b, phase, c->period_ms);
        }
    } else if (c->mode == RGB_EFFECT_BLINK) {
        if (phase * 100U >= c->period_ms * c->duty_percent)
            *out = (rgb_color_t){0};
    } else if (c->mode == RGB_EFFECT_BREATHE) {
        /* Smoothstep up/down gives a soft breath without floats or libm. */
        uint32_t triangle = phase * 2048U / c->period_ms;
        if (triangle > 1024) triangle = 2048 - triangle;
        uint32_t level = triangle * triangle * (3072U - 2U * triangle) / 1048576U;
        out->r = mix(0, out->r, level, 1024);
        out->g = mix(0, out->g, level, 1024);
        out->b = mix(0, out->b, level, 1024);
    }
    return true;
}

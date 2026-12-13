#include "rgb_control.h"

#include <stddef.h>
#include <string.h>
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define RGB_GPIO GPIO_NUM_48
#define RGB_RESOLUTION_HZ 10000000U
#define RGB_WAIT_MS 20
#define RGB_OFF_STEP 7U

static const char *TAG = "RGB";
static SemaphoreHandle_t s_mutex;
static rmt_channel_handle_t s_channel;
static rmt_encoder_handle_t s_encoder;
static bool s_enabled;
static bool s_initialized;
static bool s_faulted;
static unsigned s_color_step = RGB_OFF_STEP;
static rgb_effect_status_t s_effect;
static int64_t s_effect_started, s_effect_next;

static rgb_state_t s_state = {
    .on = false,
    .r = 255,
    .g = 255,
    .b = 255,
    .brightness = 15,
};

static const uint8_t s_colors[RGB_OFF_STEP][3] = {
    {255, 0, 0},
    {0, 255, 0},
    {0, 0, 255},
    {255, 255, 0},
    {0, 255, 255},
    {255, 0, 255},
    {255, 255, 255},
};

/* Static lifetime also keeps the payload valid if waiting for TX times out. */
static rmt_symbol_word_t s_symbols[25];

static uint8_t scaled(uint8_t component, uint8_t brightness)
{
    return (uint8_t)(((uint32_t)component * brightness + 50U) / 100U);
}

/* A failed/aborted transaction must be recycled before reusing its payload. */
static void stop_failed_transmission_locked(void)
{
    esp_err_t err = rmt_disable(s_channel);
    if (err != ESP_OK) {
        s_faulted = true;
        ESP_LOGE(TAG, "Cannot stop RMT after failure: %s; restart to recover", esp_err_to_name(err));
        return;
    }
    s_enabled = false;
    err = rmt_tx_wait_all_done(s_channel, 0);
    if (err != ESP_OK) {
        s_faulted = true;
        ESP_LOGE(TAG, "Cannot recycle RMT transaction: %s; restart to recover", esp_err_to_name(err));
    }
}

/* Caller holds s_mutex, except the single initialization before other callers. */
static esp_err_t write_locked(const rgb_state_t *state)
{
    if (s_faulted) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_enabled) {
        esp_err_t err = rmt_enable(s_channel);
        if (err != ESP_OK) {
            return err;
        }
        s_enabled = true;
    }

    esp_err_t err = rmt_encoder_reset(s_encoder);
    if (err != ESP_OK) {
        return err;
    }
    const uint8_t grb[3] = {
        state->on ? scaled(state->g, state->brightness) : 0,
        state->on ? scaled(state->r, state->brightness) : 0,
        state->on ? scaled(state->b, state->brightness) : 0,
    };
    memset(s_symbols, 0, sizeof(s_symbols));
    for (unsigned bit = 0; bit < 24; ++bit) {
        bool one = (grb[bit / 8] >> (7U - bit % 8)) & 1U;
        s_symbols[bit].level0 = 1;
        s_symbols[bit].duration0 = one ? 8 : 4;
        s_symbols[bit].level1 = 0;
        s_symbols[bit].duration1 = one ? 4 : 8;
    }
    /* Two 150 us LOW halves give a 300 us WS2812 reset/latch interval. */
    s_symbols[24].duration0 = 1500;
    s_symbols[24].duration1 = 1500;

    rmt_transmit_config_t tx = {
        .loop_count = 0,
        .flags = {
            .eot_level = 0,
            .queue_nonblocking = 1,
        },
    };
    err = rmt_transmit(s_channel, s_encoder, s_symbols, sizeof(s_symbols), &tx);
    if (err == ESP_OK) {
        err = rmt_tx_wait_all_done(s_channel, RGB_WAIT_MS);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WS2812 transmission failed: %s", esp_err_to_name(err));
        stop_failed_transmission_locked();
    }
    return err;
}

static void cleanup_init_failure(void)
{
    if (s_channel && s_enabled) {
        esp_err_t err = rmt_disable(s_channel);
        if (err != ESP_OK) {
            /* Retain the encoder and static payload if hardware cannot stop. */
            s_faulted = true;
            ESP_LOGE(TAG, "RMT initialization cleanup could not stop channel: %s", esp_err_to_name(err));
            return;
        }
        s_enabled = false;
    }
    if (s_channel) {
        esp_err_t err = rmt_del_channel(s_channel);
        if (err != ESP_OK) {
            s_faulted = true;
            ESP_LOGE(TAG, "RMT channel cleanup failed: %s", esp_err_to_name(err));
            return;
        }
        s_channel = NULL;
    }
    if (s_encoder) {
        esp_err_t err = rmt_del_encoder(s_encoder);
        if (err != ESP_OK) {
            s_faulted = true;
            ESP_LOGE(TAG, "RMT encoder cleanup failed: %s", esp_err_to_name(err));
            return;
        }
        s_encoder = NULL;
    }
    if (s_mutex) {
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
    }
}

esp_err_t rgb_control_init(void)
{
    if (s_initialized || s_mutex || s_channel || s_encoder) {
        return ESP_ERR_INVALID_STATE;
    }
    s_faulted = false;
    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) {
        return ESP_ERR_NO_MEM;
    }
    const rmt_tx_channel_config_t channel = {
        .gpio_num = RGB_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = RGB_RESOLUTION_HZ,
        .mem_block_symbols = 64,
        .trans_queue_depth = 1,
        .flags = {.with_dma = 0},
    };
    rmt_copy_encoder_config_t encoder = {};
    esp_err_t err = rmt_new_tx_channel(&channel, &s_channel);
    if (err == ESP_OK) {
        err = rmt_new_copy_encoder(&encoder, &s_encoder);
    }
    if (err == ESP_OK) {
        err = write_locked(&s_state);
    }
    if (err != ESP_OK) {
        cleanup_init_failure();
        return err;
    }
    s_initialized = true;
    return ESP_OK;
}

static unsigned color_step_for(const rgb_state_t *state)
{
    if (state->on) {
        for (unsigned i = 0; i < RGB_OFF_STEP; ++i) {
            if (state->r == s_colors[i][0] && state->g == s_colors[i][1] &&
                state->b == s_colors[i][2]) {
                return i;
            }
        }
    }
    /* An arbitrary custom color also starts the next palette cycle at red. */
    return RGB_OFF_STEP;
}

esp_err_t rgb_control_update(const rgb_state_t *state, unsigned fields, bool from_ai)
{
    if (!state || !fields || (fields & ~RGB_UPDATE_ALL) ||
        ((fields & RGB_UPDATE_BRIGHTNESS) && state->brightness > 100)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    rgb_state_t next = s_state;
    if (fields & RGB_UPDATE_POWER) next.on = state->on;
    if (fields & RGB_UPDATE_COLOR) { next.r = state->r; next.g = state->g; next.b = state->b; }
    if (fields & RGB_UPDATE_BRIGHTNESS) next.brightness = state->brightness;
    else if (from_ai && (fields & RGB_UPDATE_POWER) && next.on && !next.brightness) next.brightness = 15;
    esp_err_t err = write_locked(&next);
    if (err == ESP_OK) {
        /* Brightness alone preserves animation; power/color/manual selection
         * takes over immediately and cannot be overwritten by an old tick. */
        if ((fields & RGB_UPDATE_COLOR) || !next.on || fields == RGB_UPDATE_POWER)
            s_effect.active = false;
        if (s_effect.active) s_effect.config.brightness = next.brightness;
        if (from_ai) ++next.ai_changes;
        else ++next.web_changes;
        s_state = next;
        s_color_step = color_step_for(&next);
    }
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t rgb_control_set(const rgb_state_t *state)
{
    return rgb_control_update(state, RGB_UPDATE_ALL, false);
}

bool rgb_control_ready(void)
{
    if (!s_mutex || !s_initialized) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool ready = !s_faulted;
    xSemaphoreGive(s_mutex);
    return ready;
}

esp_err_t rgb_control_next(bool from_boot)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    rgb_state_t next = s_state;
    unsigned step = (s_color_step + 1U) % (RGB_OFF_STEP + 1U);
    next.on = step != RGB_OFF_STEP;
    if (next.on) {
        next.r = s_colors[step][0];
        next.g = s_colors[step][1];
        next.b = s_colors[step][2];
    }
    /* Off keeps the selected RGB so a later web power-on can restore it. */
    esp_err_t err = write_locked(&next);
    if (err == ESP_OK) {
        s_effect.active = false;
        if (from_boot) {
            ++next.boot_presses;
        } else {
            ++next.web_changes;
        }
        s_state = next;
        s_color_step = step;
    }
    xSemaphoreGive(s_mutex);
    return err;
}

void rgb_control_get(rgb_state_t *out)
{
    if (!out) {
        return;
    }
    if (!s_mutex) {
        *out = s_state;
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_state;
    xSemaphoreGive(s_mutex);
}

esp_err_t rgb_control_effect_start(const rgb_effect_config_t *config, bool from_ai)
{
    if (!rgb_effect_valid(config)) return ESP_ERR_INVALID_ARG;
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    rgb_color_t color;
    rgb_effect_render(config, 0, &color);
    rgb_state_t next = s_state;
    next.on = config->brightness != 0;
    next.brightness = config->brightness;
    next.r = color.r; next.g = color.g; next.b = color.b;
    esp_err_t err = write_locked(&next);
    if (err == ESP_OK) {
        if (from_ai) ++next.ai_changes; else ++next.web_changes;
        s_state = next;
        s_color_step = color_step_for(&next);
        s_effect = (rgb_effect_status_t){.active = true, .config = *config};
        s_effect_started = esp_timer_get_time();
        s_effect_next = s_effect_started + 20000;
    }
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t rgb_control_effect_stop(bool off, bool from_ai)
{
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    rgb_state_t next = s_state;
    if (off) next.on = false;
    esp_err_t err = write_locked(&next);
    if (err == ESP_OK) {
        if (from_ai) ++next.ai_changes; else ++next.web_changes;
        s_state = next;
        s_effect.active = false;
        s_color_step = color_step_for(&next);
    }
    xSemaphoreGive(s_mutex);
    return err;
}

void rgb_control_poll(void)
{
    if (!s_initialized || xSemaphoreTake(s_mutex, 0) != pdTRUE) return;
    int64_t now = esp_timer_get_time();
    if (!s_effect.active || now < s_effect_next) {
        xSemaphoreGive(s_mutex); return;
    }
    s_effect_next = now + 20000;
    s_effect.elapsed_ms = (uint64_t)(now - s_effect_started) / 1000;
    rgb_color_t color;
    bool running = rgb_effect_render(&s_effect.config, s_effect.elapsed_ms, &color);
    rgb_state_t next = s_state;
    if (running) { next.r = color.r; next.g = color.g; next.b = color.b; }
    else if (s_effect.config.end_off) next.on = false;
    esp_err_t err = ESP_OK;
    if (next.on != s_state.on || next.r != s_state.r || next.g != s_state.g || next.b != s_state.b)
        err = write_locked(&next);
    if (err == ESP_OK) { s_state = next; s_color_step = color_step_for(&next); }
    s_effect.last_error = err;
    /* No repeated RMT retry storm on a hardware failure; expose the error. */
    if (!running || err != ESP_OK) s_effect.active = false;
    xSemaphoreGive(s_mutex);
}

void rgb_control_effect_get(rgb_effect_status_t *out)
{
    if (!out) return;
    if (!s_initialized) { *out = (rgb_effect_status_t){0}; return; }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_effect;
    if (out->active) out->elapsed_ms = (uint64_t)(esp_timer_get_time() - s_effect_started) / 1000;
    xSemaphoreGive(s_mutex);
}

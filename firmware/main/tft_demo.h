#pragma once
#include <stddef.h>

#include "esp_err.h"
#include "tft_ui.h"

/* Start once; LCD owns SPI2, and initializes/renders in its own task. */
esp_err_t tft_demo_start(void);
/* Copy a snapshot; safe while the display task is drawing. */
void tft_demo_update(const tft_ui_status_t *status);
void tft_demo_show_text(const char *title, const char *text);
/* Return false when showing the old test animation instead of chat. */
bool tft_demo_next_page(void);
void tft_demo_page(int delta);
/* Priority, pageable draft view; ordinary chat/video cannot overwrite it. */
esp_err_t tft_demo_overlay(const char *title, const char *text, uint32_t *generation);
bool tft_demo_overlay_presented(uint32_t generation);
void tft_demo_overlay_clear(void);
/* Camera owns no SPI calls: all pixels are copied and sent by display_task. */
esp_err_t tft_demo_video_enable(bool enabled);
void tft_demo_video_hint(const char *hint);
bool tft_demo_video_submit(const uint16_t *wire_order_rgb565, size_t pixels);
typedef struct {
    unsigned displayed_frames, overwritten_frames, pending_frames;
    float fps;
} tft_video_metrics_t;
void tft_demo_video_metrics(tft_video_metrics_t *metrics);
/* Panel color order is fixed by the board configuration. */
bool tft_demo_color_bgr(void);
void tft_demo_color_test(void);

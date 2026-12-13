#pragma once

#include <stdbool.h>
#include <stdint.h>

#define TFT_WIDTH 128
#define TFT_HEIGHT 160

typedef struct {
    bool wifi_connected;
    char ip[16];
    int rssi;
    bool led_on;
    uint8_t red, green, blue, brightness;
    uint32_t uptime_s;
} tft_ui_status_t;

/* RGB565 framebuffer is stored in SPI wire order (high byte first). */
void tft_ui_solid(uint16_t *pixels, uint8_t red, uint8_t green, uint8_t blue);
/* Known RGB565 colors, independent of camera/YUV input. */
void tft_ui_color_bars(uint16_t *pixels);
void tft_ui_render(uint16_t *pixels, const tft_ui_status_t *status,
                   uint32_t frame, bool test_pattern);
/* Render UTF-8 Chinese text; return number of pages (at least one). */
unsigned tft_ui_chat(uint16_t *pixels, const char *title, const char *message,
                     unsigned page, bool wifi_connected, uint32_t frame);

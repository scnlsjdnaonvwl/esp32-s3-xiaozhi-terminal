#include "tft_ui.h"
#include "chat_text.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char character;
    uint8_t columns[5];
} glyph_t;

/* Compact, fixed 5x7 uppercase font; no font files or external UI library. */
static const glyph_t s_font[] = {
    {'0', {0x3e,0x51,0x49,0x45,0x3e}}, {'1', {0x00,0x42,0x7f,0x40,0x00}},
    {'2', {0x42,0x61,0x51,0x49,0x46}}, {'3', {0x21,0x41,0x45,0x4b,0x31}},
    {'4', {0x18,0x14,0x12,0x7f,0x10}}, {'5', {0x27,0x45,0x45,0x45,0x39}},
    {'6', {0x3c,0x4a,0x49,0x49,0x30}}, {'7', {0x01,0x71,0x09,0x05,0x03}},
    {'8', {0x36,0x49,0x49,0x49,0x36}}, {'9', {0x06,0x49,0x49,0x29,0x1e}},
    {'A', {0x7e,0x11,0x11,0x11,0x7e}}, {'B', {0x7f,0x49,0x49,0x49,0x36}},
    {'C', {0x3e,0x41,0x41,0x41,0x22}}, {'D', {0x7f,0x41,0x41,0x22,0x1c}},
    {'E', {0x7f,0x49,0x49,0x49,0x41}}, {'F', {0x7f,0x09,0x09,0x09,0x01}},
    {'G', {0x3e,0x41,0x49,0x49,0x7a}}, {'H', {0x7f,0x08,0x08,0x08,0x7f}},
    {'I', {0x00,0x41,0x7f,0x41,0x00}}, {'J', {0x20,0x40,0x41,0x3f,0x01}},
    {'K', {0x7f,0x08,0x14,0x22,0x41}}, {'L', {0x7f,0x40,0x40,0x40,0x40}},
    {'M', {0x7f,0x02,0x0c,0x02,0x7f}}, {'N', {0x7f,0x04,0x08,0x10,0x7f}},
    {'O', {0x3e,0x41,0x41,0x41,0x3e}}, {'P', {0x7f,0x09,0x09,0x09,0x06}},
    {'Q', {0x3e,0x41,0x51,0x21,0x5e}}, {'R', {0x7f,0x09,0x19,0x29,0x46}},
    {'S', {0x46,0x49,0x49,0x49,0x31}}, {'T', {0x01,0x01,0x7f,0x01,0x01}},
    {'U', {0x3f,0x40,0x40,0x40,0x3f}}, {'V', {0x1f,0x20,0x40,0x20,0x1f}},
    {'W', {0x3f,0x40,0x38,0x40,0x3f}}, {'X', {0x63,0x14,0x08,0x14,0x63}},
    {'Y', {0x07,0x08,0x70,0x08,0x07}}, {'Z', {0x61,0x51,0x49,0x45,0x43}},
    {':', {0x00,0x36,0x36,0x00,0x00}}, {'.', {0x00,0x60,0x60,0x00,0x00}},
    {'-', {0x08,0x08,0x08,0x08,0x08}}, {'/', {0x20,0x10,0x08,0x04,0x02}},
    {'%', {0x63,0x13,0x08,0x64,0x63}}, {'+', {0x08,0x08,0x3e,0x08,0x08}},
};

static uint16_t color(uint8_t r, uint8_t g, uint8_t b)
{
    uint16_t rgb565 = ((uint16_t)(r & 0xf8) << 8) | ((uint16_t)(g & 0xfc) << 3) | (b >> 3);
    return (uint16_t)((rgb565 >> 8) | (rgb565 << 8));
}

static void pixel(uint16_t *fb, int x, int y, uint16_t c)
{
    if ((unsigned)x < TFT_WIDTH && (unsigned)y < TFT_HEIGHT) fb[y * TFT_WIDTH + x] = c;
}

static void rect(uint16_t *fb, int x, int y, int w, int h, uint16_t c)
{
    for (int dy = 0; dy < h; ++dy)
        for (int dx = 0; dx < w; ++dx) pixel(fb, x + dx, y + dy, c);
}

static void rounded(uint16_t *fb, int x, int y, int w, int h, int radius, uint16_t c)
{
    for (int dy = 0; dy < h; ++dy) {
        for (int dx = 0; dx < w; ++dx) {
            int cx = dx < radius ? radius - dx : (dx >= w - radius ? dx - (w - radius - 1) : 0);
            int cy = dy < radius ? radius - dy : (dy >= h - radius ? dy - (h - radius - 1) : 0);
            if (cx * cx + cy * cy <= radius * radius) pixel(fb, x + dx, y + dy, c);
        }
    }
}

static void line(uint16_t *fb, int x0, int y0, int x1, int y1, uint16_t c)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1, err = dx + dy;
    for (;;) {
        pixel(fb, x0, y0, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void text(uint16_t *fb, int x, int y, const char *message, int scale, uint16_t c)
{
    for (; *message && x + 5 * scale <= TFT_WIDTH; ++message, x += 6 * scale) {
        const uint8_t *glyph = NULL;
        for (unsigned i = 0; i < sizeof(s_font) / sizeof(s_font[0]); ++i) {
            if (s_font[i].character == *message) { glyph = s_font[i].columns; break; }
        }
        if (!glyph) continue;
        for (int col = 0; col < 5; ++col)
            for (int row = 0; row < 7; ++row)
                if (glyph[col] & (1U << row)) rect(fb, x + col * scale, y + row * scale, scale, scale, c);
    }
}

static void centered(uint16_t *fb, int y, const char *message, int scale, uint16_t c)
{
    int width = (int)strlen(message) * 6 * scale - scale;
    text(fb, (TFT_WIDTH - width) / 2, y, message, scale, c);
}

void tft_ui_solid(uint16_t *pixels, uint8_t red, uint8_t green, uint8_t blue)
{
    uint16_t c = color(red, green, blue);
    for (unsigned i = 0; i < TFT_WIDTH * TFT_HEIGHT; ++i) pixels[i] = c;
}

void tft_ui_color_bars(uint16_t *fb)
{
    static const uint8_t rgb[][3] = {{255,0,0},{0,255,0},{0,0,255},{255,255,255},{128,128,128}};
    static const char *names[] = {"RED", "GREEN", "BLUE", "WHITE", "GRAY"};
    for (unsigned i = 0; i < 5; ++i) {
        unsigned y0 = i * TFT_HEIGHT / 5, y1 = (i + 1) * TFT_HEIGHT / 5;
        rect(fb, 0, y0, TFT_WIDTH, y1 - y0, color(rgb[i][0], rgb[i][1], rgb[i][2]));
        centered(fb, y0 + 8, names[i], 2, i == 2 ? color(255,255,255) : color(0,0,0));
    }
}

static void dashboard(uint16_t *fb, const tft_ui_status_t *s, uint32_t frame)
{
    uint16_t white = color(231, 243, 255), muted = color(121, 148, 178);
    uint16_t cyan = color(28, 218, 223), blue = color(50, 121, 241);
    for (int y = 0; y < TFT_HEIGHT; ++y)
        rect(fb, 0, y, TFT_WIDTH, 1, color(7, 12 + y / 20, 24 + y / 12));
    for (int y = 0; y < 34; ++y)
        rect(fb, 0, y, TFT_WIDTH, 1, color(17, 35 + (33 - y), 68 + (33 - y)));
    centered(fb, 5, "ESP32-S3", 2, white);
    centered(fb, 24, "ST7735S / 1.8 TFT", 1, cyan);

    /* A small animated robot: headphones, blinking eyes and mouth. */
    rounded(fb, 37, 40, 54, 46, 12, color(25, 55, 85));
    rounded(fb, 39, 42, 50, 42, 10, color(33, 77, 121));
    rounded(fb, 43, 46, 42, 33, 8, color(5, 20, 37));
    rounded(fb, 31, 53, 8, 23, 3, blue);
    rounded(fb, 89, 53, 8, 23, 3, blue);
    rect(fb, 62, 36, 3, 5, muted);
    rounded(fb, 60, 34, 7, 4, 1, cyan);
    bool blink = frame % 40 >= 37;
    rounded(fb, 50, blink ? 61 : 55, 8, blink ? 2 : 11, blink ? 0 : 3, cyan);
    rounded(fb, 70, blink ? 61 : 55, 8, blink ? 2 : 11, blink ? 0 : 3, cyan);
    rect(fb, 58, 71, 12, 2, color(70, 164, 199));

    /* Decorative animation only: no microphone/audio sampling is performed. */
    static const uint8_t heights[] = {3, 6, 11, 8, 4, 9, 13, 6};
    for (int i = 0; i < 12; ++i) {
        int h = heights[(frame + i * 3) % 8];
        rounded(fb, 23 + i * 7, 100 - h, 4, h, 1, i % 3 ? blue : cyan);
    }
    rounded(fb, 6, 105, 116, 29, 4, color(18, 34, 53));
    text(fb, 12, 110, s->wifi_connected ? "WI-FI ONLINE" : "LOCAL DISPLAY", 1,
         s->wifi_connected ? cyan : muted);
    text(fb, 12, 122, s->wifi_connected ? s->ip : "NO WI-FI NEEDED", 1, white);

    uint16_t led_color = s->led_on && s->brightness ? color(s->red, s->green, s->blue) : color(42, 52, 68);
    rounded(fb, 8, 139, 9, 9, 2, led_color);
    text(fb, 22, 140, s->led_on ? "RGB ON" : "RGB OFF", 1, muted);
    char buffer[24];
    snprintf(buffer, sizeof(buffer), "%luS", (unsigned long)s->uptime_s);
    text(fb, TFT_WIDTH - 7 - (int)strlen(buffer) * 6, 140, buffer, 1, white);
    for (int x = 0; x < 112; ++x)
        pixel(fb, 8 + x, 154, x < (int)(frame % 112) ? cyan : color(26, 48, 66));
}

static void pattern(uint16_t *fb, const tft_ui_status_t *s, uint32_t frame)
{
    uint16_t white = color(255, 255, 255), muted = color(142, 166, 195);
    tft_ui_solid(fb, 8, 15, 28);
    centered(fb, 7, "DISPLAY TEST", 1, white);
    centered(fb, 20, "128 X 160 / RGB565", 1, muted);
    static const uint8_t colors[8][3] = {
        {255,0,0}, {0,255,0}, {0,0,255}, {255,255,0},
        {0,255,255}, {255,0,255}, {255,255,255}, {0,0,0}
    };
    for (int i = 0; i < 8; ++i)
        rect(fb, 8 + i * 14, 34, 14, 31, color(colors[i][0], colors[i][1], colors[i][2]));
    text(fb, 12, 69, "R", 1, white);
    text(fb, 26, 69, "G", 1, white);
    text(fb, 40, 69, "B", 1, white);
    for (int x = 0; x < 112; ++x) {
        uint8_t value = x * 255 / 111;
        rect(fb, 8 + x, 84, 1, 17, color(value, value, value));
    }
    text(fb, 8, 106, "GRAY 0", 1, muted);
    text(fb, 102, 106, "255", 1, muted);
    for (int y = 120; y < 142; ++y)
        for (int x = 8; x < 120; ++x)
            pixel(fb, x, y, ((x / 4 + y / 4) & 1) ? color(229, 242, 255) : color(17, 45, 73));
    line(fb, 8 + frame % 112, 119, 8 + frame % 112, 142, color(255, 132, 42));
    char buffer[24];
    if (s->wifi_connected) snprintf(buffer, sizeof(buffer), "RSSI %d DBM", s->rssi);
    else snprintf(buffer, sizeof(buffer), "SPI COLOR + MOTION");
    centered(fb, 148, buffer, 1, muted);
    /* Exact full-screen border reveals cropping and wrong RAM offsets. */
    line(fb, 0, 0, 127, 0, white);
    line(fb, 0, 159, 127, 159, white);
    line(fb, 0, 0, 0, 159, white);
    line(fb, 127, 0, 127, 159, white);
}

void tft_ui_render(uint16_t *pixels, const tft_ui_status_t *status,
                   uint32_t frame, bool test_pattern)
{
    if (test_pattern) pattern(pixels, status, frame);
    else dashboard(pixels, status, frame);
}

extern const uint8_t chat_font_start[] asm("_binary_wqy12_bin_start");
extern const uint8_t chat_font_end[] asm("_binary_wqy12_bin_end");

static uint16_t font_u16(const uint8_t *p)
{
    return p[0] | ((uint16_t)p[1] << 8);
}

static const uint8_t *font_find(uint32_t code)
{
    if (code > 0xffff || chat_font_end - chat_font_start < 8) return NULL;
    uint32_t count = chat_font_start[4] | ((uint32_t)chat_font_start[5] << 8) |
                     ((uint32_t)chat_font_start[6] << 16) | ((uint32_t)chat_font_start[7] << 24);
    uint32_t left = 0, right = count;
    while (left < right) {
        uint32_t mid = left + (right - left) / 2;
        const uint8_t *record = chat_font_start + 8 + mid * 32;
        uint16_t actual = font_u16(record);
        if (actual < code) left = mid + 1;
        else if (actual > code) right = mid;
        else return record;
    }
    return NULL;
}

static int unicode_width(uint32_t cp)
{
    const uint8_t *glyph = font_find(cp);
    return glyph ? glyph[2] : 12;
}

static void unicode_glyph(uint16_t *fb, int x, int y, uint32_t cp, uint16_t c)
{
    const uint8_t *glyph = font_find(cp);
    if (!glyph) {
        line(fb, x + 1, y + 2, x + 9, y + 2, c);
        line(fb, x + 1, y + 11, x + 9, y + 11, c);
        line(fb, x + 1, y + 2, x + 1, y + 11, c);
        line(fb, x + 9, y + 2, x + 9, y + 11, c);
        return;
    }
    for (int row = 0; row < 14; ++row) {
        uint16_t mask = font_u16(glyph + 4 + row * 2);
        for (int col = 0; col < 12; ++col)
            if (mask & (1U << (15 - col))) pixel(fb, x + col, y + row, c);
    }
}

static unsigned unicode_pages(uint16_t *fb, const char *message, unsigned selected, uint16_t c)
{
    const char *p = message;
    unsigned row = 0;
    int x = 8;
    while (*p) {
        uint32_t cp = chat_utf8_next(&p);
        if (cp == '\r') continue;
        if (cp == '\n') { ++row; x = 8; continue; }
        if (cp == '\t') cp = ' ';
        int width = unicode_width(cp);
        if (x + width > 120) { ++row; x = 8; }
        if (fb && row / 7 == selected) unicode_glyph(fb, x, 27 + (row % 7) * 16, cp, c);
        x += width;
    }
    return row / 7 + 1;
}

unsigned tft_ui_chat(uint16_t *pixels, const char *title, const char *message,
                     unsigned page, bool wifi_connected, uint32_t frame)
{
    tft_ui_solid(pixels, 7, 15, 28);
    rect(pixels, 0, 0, 128, 22, color(20, 43, 66));
    const char *p = title;
    int x = 8;
    while (*p && x < 105) {
        uint32_t cp = chat_utf8_next(&p);
        int width = unicode_width(cp);
        if (x + width > 108) break;
        unicode_glyph(pixels, x, 3, cp, color(33, 217, 219));
        x += width;
    }
    rounded(pixels, 114, 8, 5, 5, 1, wifi_connected ? color(72, 207, 134) : color(226, 167, 59));
    unsigned pages = unicode_pages(NULL, message, 0, 0);
    unsigned current = page % pages;
    unicode_pages(pixels, message, current, color(231, 242, 251));
    line(pixels, 8, 142, 119, 142, color(36, 57, 78));
    char footer[24];
    snprintf(footer, sizeof(footer), "%u/%u  BOOT NEXT", current + 1, pages);
    text(pixels, 8, 148, footer, 1, color(128, 156, 184));
    pixel(pixels, 119, 155, (frame & 4) ? color(35, 212, 213) : color(20, 51, 66));
    return pages;
}

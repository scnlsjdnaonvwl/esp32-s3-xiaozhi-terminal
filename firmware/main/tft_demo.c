#include "tft_demo.h"
#include "chat_text.h"
#include <stdlib.h>
#include <string.h>
#include "sdkconfig.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

/* Same GPIO mapping as the carrier schematic. TFT SDA/SCL are SPI, not I2C. */
#define TFT_PIN_SCLK GPIO_NUM_12
#define TFT_PIN_MOSI GPIO_NUM_11
#define TFT_PIN_RST  GPIO_NUM_14
#define TFT_PIN_DC   GPIO_NUM_13
#define TFT_PIN_CS   GPIO_NUM_10
#define TFT_HOST SPI2_HOST
#define TFT_CHUNK_ROWS 16
#define TFT_CHUNK_BYTES (TFT_WIDTH * TFT_CHUNK_ROWS * sizeof(uint16_t))

static const char *TAG = "TFT";
static spi_device_handle_t s_lcd;
static uint16_t *s_dma_chunk;
static bool s_bus_initialized;
static bool s_started;
static TaskHandle_t s_display_task;
static portMUX_TYPE s_status_lock = portMUX_INITIALIZER_UNLOCKED;
static tft_ui_status_t s_status;
typedef struct {
    bool active;
    char title[48];
    char text[6144];
    unsigned page, pages;
    int64_t flip_at;
} text_screen_t;
static text_screen_t s_text;
static text_screen_t *s_overlay;
static uint32_t s_overlay_generation, s_overlay_presented;
static SemaphoreHandle_t s_text_lock;
static struct {
    bool active, ready, displayed;
    uint16_t *pixels;
    char hint[384];
    unsigned generation, presented, overwritten, fps_frames;
    int64_t fps_at, color_test_until;
    float fps;
} s_video;

static uint8_t panel_madctl(void)
{
    uint8_t value = 0xc0;
#ifdef CONFIG_APP_TFT_ROTATE_180
    value ^= 0xc0;
#endif
#ifdef CONFIG_APP_TFT_BGR
    value |= 0x08;
#endif
    return value;
}

static esp_err_t lcd_write(bool data, const void *bytes, size_t length)
{
    ESP_RETURN_ON_ERROR(gpio_set_level(TFT_PIN_DC, data), TAG, "DC GPIO");
    spi_transaction_t transaction = {.length = length * 8};
    if (length <= sizeof(transaction.tx_data)) {
        transaction.flags = SPI_TRANS_USE_TXDATA;
        memcpy(transaction.tx_data, bytes, length);
    } else {
        transaction.tx_buffer = bytes;
    }
    /* Synchronous interrupt transactions let Wi-Fi/BOOT tasks run during DMA. */
    return spi_device_transmit(s_lcd, &transaction);
}

static esp_err_t lcd_command(uint8_t command, const uint8_t *parameters, size_t count)
{
    ESP_RETURN_ON_ERROR(lcd_write(false, &command, 1), TAG, "LCD command 0x%02x", command);
    if (count) return lcd_write(true, parameters, count);
    return ESP_OK;
}

static esp_err_t lcd_init(void)
{
    gpio_config_t outputs = {
        .pin_bit_mask = (1ULL << TFT_PIN_DC) | (1ULL << TFT_PIN_RST),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&outputs), TAG, "LCD GPIO init");
    gpio_set_level(TFT_PIN_DC, 0);
    gpio_set_level(TFT_PIN_RST, 1);
    spi_bus_config_t bus = {
        .mosi_io_num = TFT_PIN_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = TFT_PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = TFT_CHUNK_BYTES,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(TFT_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "SPI2 init");
    s_bus_initialized = true;
    spi_device_interface_config_t device = {
        .clock_speed_hz = CONFIG_APP_TFT_SPI_MHZ * 1000000,
        .mode = 0,
        .spics_io_num = TFT_PIN_CS,
        .queue_size = 1,
        .flags = SPI_DEVICE_HALFDUPLEX,
    };
    ESP_RETURN_ON_ERROR(spi_bus_add_device(TFT_HOST, &device, &s_lcd), TAG, "SPI LCD device");
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(TFT_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(TFT_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(120));
    ESP_RETURN_ON_ERROR(lcd_command(0x01, NULL, 0), TAG, "SWRESET");
    vTaskDelay(pdMS_TO_TICKS(150));
    ESP_RETURN_ON_ERROR(lcd_command(0x11, NULL, 0), TAG, "SLPOUT");
    vTaskDelay(pdMS_TO_TICKS(150));

    /* ST7735S normal-mode frame timing, power and gamma configuration. */
    static const struct {
        uint8_t command, count, data[16];
    } init[] = {
        {0xb1, 3, {0x01,0x2c,0x2d}},
        {0xb2, 3, {0x01,0x2c,0x2d}},
        {0xb3, 6, {0x01,0x2c,0x2d,0x01,0x2c,0x2d}},
        {0xb4, 1, {0x07}},
        {0xc0, 3, {0xa2,0x02,0x84}},
        {0xc1, 1, {0xc5}},
        {0xc2, 2, {0x0a,0x00}},
        {0xc3, 2, {0x8a,0x2a}},
        {0xc4, 2, {0x8a,0xee}},
        {0xc5, 1, {0x0e}},
        {0xe0,16, {0x02,0x1c,0x07,0x12,0x37,0x32,0x29,0x2d,0x29,0x25,0x2b,0x39,0x00,0x01,0x03,0x10}},
        {0xe1,16, {0x03,0x1d,0x07,0x06,0x2e,0x2c,0x29,0x2d,0x2e,0x2e,0x37,0x3f,0x00,0x00,0x02,0x10}},
        {0x3a, 1, {0x05}}, /* COLMOD: RGB565, two bytes per pixel. */
    };
    for (unsigned i = 0; i < sizeof(init) / sizeof(init[0]); ++i)
        ESP_RETURN_ON_ERROR(lcd_command(init[i].command, init[i].data, init[i].count), TAG, "ST7735S init");

    /* Fixed RGB order and whole-panel orientation apply to every render path. */
    uint8_t madctl = panel_madctl();
    ESP_RETURN_ON_ERROR(lcd_command(0x36, &madctl, 1), TAG, "MADCTL");
#ifdef CONFIG_APP_TFT_INVERT
    ESP_RETURN_ON_ERROR(lcd_command(0x21, NULL, 0), TAG, "INVON");
#else
    ESP_RETURN_ON_ERROR(lcd_command(0x20, NULL, 0), TAG, "INVOFF");
#endif
    ESP_RETURN_ON_ERROR(lcd_command(0x13, NULL, 0), TAG, "NORON");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(lcd_command(0x29, NULL, 0), TAG, "DISPON");
    vTaskDelay(pdMS_TO_TICKS(100));
    ESP_LOGI(TAG, "ST7735S 128x160, SPI%d MHz, SCLK=12 MOSI=11 RST=14 DC=13 CS=10, offset=%d/%d, MADCTL=0x%02x",
             CONFIG_APP_TFT_SPI_MHZ, CONFIG_APP_TFT_X_OFFSET, CONFIG_APP_TFT_Y_OFFSET, madctl);
    ESP_LOGI(TAG, "Write-only display: SPI success does not prove the panel is connected. BLK needs its external backlight supply.");
    return ESP_OK;
}

static esp_err_t lcd_present(const uint16_t *pixels)
{
    uint16_t x0 = CONFIG_APP_TFT_X_OFFSET, y0 = CONFIG_APP_TFT_Y_OFFSET;
    uint16_t x1 = x0 + TFT_WIDTH - 1, y1 = y0 + TFT_HEIGHT - 1;
    uint8_t columns[] = {x0 >> 8, x0 & 255, x1 >> 8, x1 & 255};
    uint8_t rows[] = {y0 >> 8, y0 & 255, y1 >> 8, y1 & 255};
    ESP_RETURN_ON_ERROR(lcd_command(0x2a, columns, sizeof(columns)), TAG, "CASET");
    ESP_RETURN_ON_ERROR(lcd_command(0x2b, rows, sizeof(rows)), TAG, "RASET");
    ESP_RETURN_ON_ERROR(lcd_command(0x2c, NULL, 0), TAG, "RAMWR");
    /* The complete image lives in PSRAM; only this small staging block needs internal DMA RAM.
       Transmit is synchronous, so the next copy cannot overwrite an in-flight transfer. */
    for (int row = 0; row < TFT_HEIGHT; row += TFT_CHUNK_ROWS) {
        int rows_left = TFT_HEIGHT - row;
        size_t bytes = TFT_WIDTH * (rows_left < TFT_CHUNK_ROWS ? rows_left : TFT_CHUNK_ROWS) * sizeof(uint16_t);
        memcpy(s_dma_chunk, pixels + row * TFT_WIDTH, bytes);
        ESP_RETURN_ON_ERROR(lcd_write(true, s_dma_chunk, bytes), TAG, "LCD pixels");
    }
    return ESP_OK;
}

static void display_task(void *argument)
{
    (void)argument;
    uint16_t *pixels = heap_caps_malloc(TFT_WIDTH * TFT_HEIGHT * sizeof(uint16_t),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pixels) pixels = heap_caps_malloc(TFT_WIDTH * TFT_HEIGHT * sizeof(uint16_t),
                                          MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s_dma_chunk = heap_caps_malloc(TFT_CHUNK_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    text_screen_t *snapshot = heap_caps_malloc(sizeof(*snapshot), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!snapshot) snapshot = malloc(sizeof(*snapshot));
    esp_err_t err = pixels && snapshot && s_dma_chunk ? lcd_init() : ESP_ERR_NO_MEM;
    if (err == ESP_OK) {
        static const uint8_t checks[4][3] = {{255,0,0},{0,255,0},{0,0,255},{255,255,255}};
        static const char *names[] = {"RED", "GREEN", "BLUE", "WHITE"};
        for (unsigned i = 0; i < 4 && err == ESP_OK; ++i) {
            ESP_LOGI(TAG, "Visual color check: %s", names[i]);
            tft_ui_solid(pixels, checks[i][0], checks[i][1], checks[i][2]);
            err = lcd_present(pixels);
            vTaskDelay(pdMS_TO_TICKS(350));
        }
    }
    int64_t demo_started_at = esp_timer_get_time();
    uint32_t frame = 0;
    while (err == ESP_OK) {
        tft_ui_status_t status;
        portENTER_CRITICAL(&s_status_lock);
        status = s_status;
        portEXIT_CRITICAL(&s_status_lock);
        status.uptime_s = esp_timer_get_time() / 1000000;
        /* 12 s dashboard, then 6 s diagnostic pattern. */
        bool test_pattern = ((esp_timer_get_time() - demo_started_at) / 1000000) % 18 >= 12;
        xSemaphoreTake(s_text_lock, portMAX_DELAY);
        text_screen_t *screen = s_overlay ? s_overlay : &s_text;
        bool overlay_active = s_overlay != NULL;
        uint32_t overlay_generation = s_overlay_generation;
        if (screen->active && screen->pages > 1 && esp_timer_get_time() >= screen->flip_at) {
            screen->page = (screen->page + 1) % screen->pages;
            screen->flip_at = esp_timer_get_time() + 8000000;
        }
        *snapshot = *screen;
        bool video_active = s_video.active && !overlay_active, video_ready = s_video.ready, video_displayed = s_video.displayed;
        bool color_test = !overlay_active && esp_timer_get_time() < s_video.color_test_until;
        unsigned video_generation = s_video.generation;
        char video_hint[sizeof(s_video.hint)];
        if (video_active) {
            memcpy(video_hint, s_video.hint, sizeof(video_hint));
            if (video_ready && !color_test) {
                memcpy(pixels, s_video.pixels, TFT_WIDTH * TFT_HEIGHT * sizeof(uint16_t));
                /* Consume the single pending image. No completed-image history is kept. */
                s_video.ready = false;
            }
        }
        xSemaphoreGive(s_text_lock);
        bool present = true;
        if (color_test) {
            tft_ui_color_bars(pixels);
        } else if (video_active) {
            /* The panel retains its own displayed pixels; only send when a new frame/hint is needed. */
            if (!video_ready) {
                if (video_displayed) present = false;
                else tft_ui_chat(pixels, "USB 摄像头", video_hint, 0, status.wifi_connected, frame++);
            }
        } else if (snapshot->active) {
            unsigned pages = tft_ui_chat(pixels, snapshot->title, snapshot->text, snapshot->page,
                                         status.wifi_connected, frame++);
            xSemaphoreTake(s_text_lock, portMAX_DELAY);
            screen = s_overlay ? s_overlay : &s_text;
            if (!strcmp(screen->title, snapshot->title) && !strcmp(screen->text, snapshot->text))
                screen->pages = pages;
            xSemaphoreGive(s_text_lock);
        } else {
            tft_ui_render(pixels, &status, frame++, test_pattern);
        }
        if (present) err = lcd_present(pixels);
        xSemaphoreTake(s_text_lock, portMAX_DELAY);
        if (err == ESP_OK && overlay_active && s_overlay && s_overlay_generation == overlay_generation)
            s_overlay_presented = overlay_generation;
        if (err == ESP_OK && video_active && video_ready && !color_test &&
            s_video.active && s_video.generation == video_generation) {
            ++s_video.presented; s_video.displayed = true;
        }
        int64_t now = esp_timer_get_time();
        if (s_video.active && now - s_video.fps_at >= 1000000) {
            s_video.fps = (s_video.presented - s_video.fps_frames) * 1000000.0f / (now - s_video.fps_at);
            s_video.fps_frames = s_video.presented; s_video.fps_at = now;
        }
        xSemaphoreGive(s_text_lock);
        /* Camera mode is notified immediately on new pixels, without the old fixed 80 ms delay. */
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(video_active && (video_ready || video_displayed) && !color_test ? 10 : 80));
    }
    ESP_LOGE(TAG, "TFT stopped: %s. Check wiring/power/configuration; RGB and Wi-Fi continue.", esp_err_to_name(err));
    if (s_lcd) { spi_bus_remove_device(s_lcd); s_lcd = NULL; }
    if (s_bus_initialized) { spi_bus_free(TFT_HOST); s_bus_initialized = false; }
    heap_caps_free(pixels);
    heap_caps_free(s_dma_chunk); s_dma_chunk = NULL;
    free(snapshot);
    s_display_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t tft_demo_start(void)
{
#ifndef CONFIG_APP_TFT_ENABLE
    return ESP_OK;
#endif
    if (s_started) return ESP_ERR_INVALID_STATE;
    s_text_lock = xSemaphoreCreateMutex();
    if (!s_text_lock) return ESP_ERR_NO_MEM;
    if (xTaskCreate(display_task, "tft_demo", 4096, NULL, 2, &s_display_task) != pdPASS) {
        vSemaphoreDelete(s_text_lock);
        s_text_lock = NULL;
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    return ESP_OK;
}

void tft_demo_show_text(const char *title, const char *text)
{
    if (!s_text_lock) return;
    xSemaphoreTake(s_text_lock, portMAX_DELAY);
    if (!s_text.active || strcmp(s_text.title, title) || strcmp(s_text.text, text)) {
        s_text.active = true;
        chat_text_copy(s_text.title, sizeof(s_text.title), title);
        chat_text_copy(s_text.text, sizeof(s_text.text), text);
        s_text.page = 0;
        s_text.pages = 1;
        s_text.flip_at = esp_timer_get_time() + 8000000;
    }
    xSemaphoreGive(s_text_lock);
}

bool tft_demo_next_page(void)
{
    if (!s_text_lock) return false;
    xSemaphoreTake(s_text_lock, portMAX_DELAY);
    text_screen_t *screen = s_overlay ? s_overlay : &s_text;
    bool active = screen->active;
    if (active) {
        screen->page = (screen->page + 1) % screen->pages;
        screen->flip_at = esp_timer_get_time() + 8000000;
    }
    xSemaphoreGive(s_text_lock);
    return active;
}

void tft_demo_page(int delta)
{
    if (!s_text_lock) return;
    xSemaphoreTake(s_text_lock, portMAX_DELAY);
    text_screen_t *screen = s_overlay ? s_overlay : &s_text;
    if (screen->active) {
        screen->page = (screen->page + screen->pages + (delta < 0 ? -1 : 1)) % screen->pages;
        screen->flip_at = esp_timer_get_time() + 8000000;
    }
    xSemaphoreGive(s_text_lock);
}

void tft_demo_update(const tft_ui_status_t *status)
{
    if (!status) return;
    portENTER_CRITICAL(&s_status_lock);
    s_status = *status;
    portEXIT_CRITICAL(&s_status_lock);
}

esp_err_t tft_demo_overlay(const char *title, const char *text, uint32_t *generation)
{
    if (!s_text_lock || !s_display_task) return ESP_ERR_INVALID_STATE;
    text_screen_t *next = heap_caps_malloc(sizeof(*next), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!next) return ESP_ERR_NO_MEM;
    memset(next, 0, sizeof(*next));
    next->active = true; next->pages = 1;
    chat_text_copy(next->title, sizeof(next->title), title);
    chat_text_copy(next->text, sizeof(next->text), text);
    next->flip_at = esp_timer_get_time() + 8000000;
    xSemaphoreTake(s_text_lock, portMAX_DELAY);
    free(s_overlay); s_overlay = next;
    if (!++s_overlay_generation) ++s_overlay_generation;
    s_overlay_presented = 0;
    if (generation) *generation = s_overlay_generation;
    xSemaphoreGive(s_text_lock);
    xTaskNotifyGive(s_display_task);
    return ESP_OK;
}

bool tft_demo_overlay_presented(uint32_t generation)
{
    if (!s_text_lock) return false;
    xSemaphoreTake(s_text_lock, portMAX_DELAY);
    bool shown = s_overlay && generation && s_overlay_generation == generation && s_overlay_presented == generation;
    xSemaphoreGive(s_text_lock);
    return shown;
}

void tft_demo_overlay_clear(void)
{
    if (!s_text_lock) return;
    xSemaphoreTake(s_text_lock, portMAX_DELAY);
    free(s_overlay); s_overlay = NULL; s_overlay_presented = 0;
    xSemaphoreGive(s_text_lock);
    if (s_display_task) xTaskNotifyGive(s_display_task);
}

esp_err_t tft_demo_video_enable(bool enabled)
{
    if (!s_text_lock) return ESP_ERR_INVALID_STATE;
    uint16_t *allocated = NULL;
    if (enabled) {
        xSemaphoreTake(s_text_lock, portMAX_DELAY);
        bool active = s_video.active;
        xSemaphoreGive(s_text_lock);
        if (active) return ESP_OK;
        allocated = heap_caps_malloc(TFT_WIDTH * TFT_HEIGHT * sizeof(uint16_t),
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!allocated) return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_text_lock, portMAX_DELAY);
    if (!enabled && s_video.active) {
        s_video.active = s_video.ready = s_video.displayed = false;
        ++s_video.generation; s_video.color_test_until = 0;
        s_video.fps = 0;
        free(s_video.pixels); s_video.pixels = NULL;
    } else if (enabled && !s_video.active) {
        s_video.pixels = allocated; allocated = NULL;
        s_video.active = true; s_video.ready = s_video.displayed = false;
        ++s_video.generation;
        s_video.presented = s_video.overwritten = s_video.fps_frames = 0;
        s_video.fps = 0; s_video.fps_at = esp_timer_get_time(); s_video.color_test_until = 0;
        chat_text_copy(s_video.hint, sizeof(s_video.hint), "正在启动 USB 摄像头……\n\nSW9 或手机网页可退出预览。");
    }
    xSemaphoreGive(s_text_lock);
    free(allocated);
    if (s_display_task) xTaskNotifyGive(s_display_task);
    return ESP_OK;
}

void tft_demo_video_hint(const char *hint)
{
    if (!s_text_lock || !hint) return;
    xSemaphoreTake(s_text_lock, portMAX_DELAY);
    chat_text_copy(s_video.hint, sizeof(s_video.hint), hint);
    s_video.ready = s_video.displayed = false;
    xSemaphoreGive(s_text_lock);
}

bool tft_demo_video_submit(const uint16_t *pixels, size_t count)
{
    if (!s_text_lock || !pixels || count != TFT_WIDTH * TFT_HEIGHT) return false;
    xSemaphoreTake(s_text_lock, portMAX_DELAY);
    bool accepted = s_video.active && s_video.pixels;
    if (accepted) {
        if (s_video.ready) ++s_video.overwritten;
        memcpy(s_video.pixels, pixels, count * sizeof(uint16_t));
        s_video.ready = true;
    }
    xSemaphoreGive(s_text_lock);
    if (accepted && s_display_task) xTaskNotifyGive(s_display_task);
    return accepted;
}

void tft_demo_video_metrics(tft_video_metrics_t *metrics)
{
    if (!metrics) return;
    *metrics = (tft_video_metrics_t){0};
    if (!s_text_lock) return;
    xSemaphoreTake(s_text_lock, portMAX_DELAY);
    metrics->displayed_frames = s_video.presented;
    metrics->overwritten_frames = s_video.overwritten;
    metrics->pending_frames = s_video.ready ? 1 : 0;
    metrics->fps = s_video.fps;
    xSemaphoreGive(s_text_lock);
}

bool tft_demo_color_bgr(void)
{
#ifdef CONFIG_APP_TFT_BGR
    return true;
#else
    return false;
#endif
}

void tft_demo_color_test(void)
{
    if (!s_text_lock) return;
    xSemaphoreTake(s_text_lock, portMAX_DELAY);
    s_video.color_test_until = esp_timer_get_time() + 5000000;
    xSemaphoreGive(s_text_lock);
    if (s_display_task) xTaskNotifyGive(s_display_task);
}

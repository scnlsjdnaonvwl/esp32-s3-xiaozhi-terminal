#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <inttypes.h>
#include <string.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "driver/rmt_encoder.h"
#include "driver/temperature_sensor.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_partition.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "hardware_tests.h"

#define RGB_GPIO GPIO_NUM_48
#define BOOT_GPIO GPIO_NUM_0
#define EXPECTED_FLASH (16U * 1024U * 1024U)
#define EXPECTED_PSRAM (8U * 1024U * 1024U)
#define FLASH_TEST_OFFSET 0xFF0000U
#define FLASH_TEST_SIZE 0x10000U
#define CHUNK_WORDS 16384U

static const char *TAG = "BOARD";
static rmt_channel_handle_t s_rgb_channel;
static rmt_encoder_handle_t s_rgb_encoder;
static temperature_sensor_handle_t s_temperature;
static bool s_rgb_ready;
static bool s_boot_ready;
static bool s_boot_seen_idle, s_boot_pending;
static bool s_cpu_pass, s_ram_pass, s_psram_pass, s_flash_pass;
static uint32_t s_boot_presses;
static uint32_t s_ram_bytes, s_psram_bytes;
static StaticEventGroup_t s_cpu_event_storage;
static EventGroupHandle_t s_cpu_events;
static struct {
    int requested_core;
    int actual_core;
    uint32_t checksum;
} s_cpu_results[2];

static bool checked(esp_err_t err, const char *operation)
{
    if (err == ESP_OK) return true;
    ESP_LOGE(TAG, "[FAIL] %s: %s", operation, esp_err_to_name(err));
    return false;
}

static bool rgb_set(uint8_t red, uint8_t green, uint8_t blue)
{
    if (!s_rgb_ready) return false;
    /* One GRB pixel fits entirely in RMT hardware RAM, avoiding refill jitter. */
    const uint8_t grb[3] = {green, red, blue};
    rmt_symbol_word_t symbols[25] = {0};
    for (unsigned bit = 0; bit < 24; ++bit) {
        bool one = (grb[bit / 8] >> (7 - bit % 8)) & 1;
        symbols[bit].level0 = 1;
        symbols[bit].duration0 = one ? 8 : 4;  /* 0.8 / 0.4 us at 10 MHz */
        symbols[bit].level1 = 0;
        symbols[bit].duration1 = one ? 4 : 8;
    }
    /* 300 us low: supports both older and newer WS2812 reset timings. */
    symbols[24].duration0 = 1500;
    symbols[24].duration1 = 1500;
    rmt_transmit_config_t tx = {.loop_count = 0};
    esp_err_t err = rmt_transmit(s_rgb_channel, s_rgb_encoder,
                               symbols, sizeof(symbols), &tx);
    if (err == ESP_OK) err = rmt_tx_wait_all_done(s_rgb_channel, 1000);
    if (!checked(err, "WS2812 RMT transmission")) {
        s_rgb_ready = false;
        return false;
    }
    return true;
}

void hardware_tests_init(void)
{
    gpio_config_t boot = {
        .pin_bit_mask = 1ULL << BOOT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    s_boot_ready = checked(gpio_config(&boot), "BOOT GPIO0 input");
    rmt_tx_channel_config_t rgb = {
        .gpio_num = RGB_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10000000,
        .mem_block_symbols = 64,
        .trans_queue_depth = 1,
    };
    rmt_copy_encoder_config_t encoder = {};
    if (checked(rmt_new_tx_channel(&rgb, &s_rgb_channel), "RGB RMT channel") &&
        checked(rmt_new_copy_encoder(&encoder, &s_rgb_encoder), "RGB encoder") &&
        checked(rmt_enable(s_rgb_channel), "RGB RMT enable")) {
        s_rgb_ready = true;
        rgb_set(12, 0, 0);
        ESP_LOGI(TAG, "[MANUAL] GPIO48 WS2812: red / green / blue / white, 1 s each");
    }
    temperature_sensor_config_t temp = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 80);
    if (checked(temperature_sensor_install(&temp, &s_temperature), "Temperature sensor install")) {
        if (!checked(temperature_sensor_enable(s_temperature), "Temperature sensor enable")) {
            temperature_sensor_uninstall(s_temperature);
            s_temperature = NULL;
        }
    }
}

static void cpu_worker(void *arg)
{
    unsigned index = (unsigned)(uintptr_t)arg;
    volatile uint32_t value = 0x12345678U;
    s_cpu_results[index].actual_core = xPortGetCoreID();
    for (unsigned i = 0; i < 20000; ++i) {
        value = value * 1664525U + 1013904223U;
        if ((i & 1023U) == 0) vTaskDelay(1);
    }
    s_cpu_results[index].checksum = value;
    xEventGroupSetBits(s_cpu_events, 1U << index);
    vTaskDelete(NULL);
}

static bool test_cpu(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    ESP_LOGI(TAG, "ESP-IDF %s; chip model=%d revision=%d, cores=%d; reset reason=%d",
             esp_get_idf_version(), chip.model, chip.revision, chip.cores, esp_reset_reason());
    uint8_t mac[6];
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        ESP_LOGI(TAG, "STA MAC %02X:%02X:%02X:%02X:%02X:%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
    if (chip.model != CHIP_ESP32S3 || chip.cores != 2) {
        ESP_LOGE(TAG, "[FAIL] Expected dual-core ESP32-S3");
        return false;
    }
    s_cpu_events = xEventGroupCreateStatic(&s_cpu_event_storage);
    for (unsigned core = 0; core < 2; ++core) {
        s_cpu_results[core].requested_core = core;
        if (xTaskCreatePinnedToCore(cpu_worker, "cpu_check", 2048,
                                   (void *)(uintptr_t)core, 3, NULL, core) != pdPASS) {
            ESP_LOGE(TAG, "[FAIL] Cannot create task on core %u", core);
            return false;
        }
    }
    EventBits_t done = xEventGroupWaitBits(s_cpu_events, 3, pdFALSE, pdTRUE, pdMS_TO_TICKS(10000));
    if ((done & 3) != 3) {
        ESP_LOGE(TAG, "[FAIL] CPU test timed out (bits=%u)", (unsigned)done);
        return false;
    }
    bool pass = true;
    for (unsigned core = 0; core < 2; ++core) {
        bool ok = s_cpu_results[core].actual_core == (int)core &&
                  s_cpu_results[core].checksum == 0x44921518U;
        ESP_LOGI(TAG, "[%s] CPU%u scheduled on core %d; checksum=0x%08" PRIx32,
                 ok ? "PASS" : "FAIL", core, s_cpu_results[core].actual_core,
                 s_cpu_results[core].checksum);
        pass &= ok;
    }
    return pass;
}

static uint32_t memory_pattern(size_t index, unsigned phase)
{
    switch (phase) {
    case 0: return 0;
    case 1: return UINT32_MAX;
    case 2: return 0xAAAAAAAAU;
    case 3: return 0x55555555U;
    case 4: return ((uint32_t)index * 0x9E3779B1U) ^ 0xA5C3F17BU;
    default: return ~(((uint32_t)index * 0x9E3779B1U) ^ 0xA5C3F17BU);
    }
}

static bool memory_check(volatile uint32_t *memory, size_t bytes, const char *name)
{
    const size_t words = bytes / sizeof(uint32_t);
    /* Whole-buffer write then read; PSRAM region is larger than CPU cache. */
    for (unsigned phase = 0; phase < 6; ++phase) {
        for (size_t i = 0; i < words; ++i) {
            memory[i] = memory_pattern(i, phase);
            if ((i % CHUNK_WORDS) == CHUNK_WORDS - 1) vTaskDelay(1);
        }
        for (size_t i = 0; i < words; ++i) {
            uint32_t expected = memory_pattern(i, phase);
            uint32_t actual = memory[i];
            if (actual != expected) {
                ESP_LOGE(TAG, "[FAIL] %s phase=%u offset=0x%zx read=%08" PRIx32
                         " expected=%08" PRIx32, name, phase, i * 4, actual, expected);
                return false;
            }
            if ((i % CHUNK_WORDS) == CHUNK_WORDS - 1) vTaskDelay(1);
        }
        ESP_LOGI(TAG, "%s pattern %u/6 OK (%u bytes)", name, phase + 1, (unsigned)bytes);
    }
    return true;
}

static bool test_internal_ram(void)
{
    const size_t bytes = 64 * 1024;
    uint32_t *memory = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!memory) {
        ESP_LOGE(TAG, "[FAIL] Cannot allocate internal RAM test block (%u bytes)", (unsigned)bytes);
        return false;
    }
    s_ram_bytes = bytes;
    bool pass = memory_check(memory, bytes, "Internal RAM");
    heap_caps_free(memory);
    ESP_LOGI(TAG, "[%s] Internal RAM: allocated 64 KiB region tested", pass ? "PASS" : "FAIL");
    return pass;
}

static bool test_psram(void)
{
    if (!esp_psram_is_initialized()) {
        ESP_LOGE(TAG, "[FAIL] PSRAM not initialized; expected 8 MiB Octal PSRAM");
        return false;
    }
    size_t physical = esp_psram_get_size();
    ESP_LOGI(TAG, "PSRAM physical=%u bytes, free=%u bytes", (unsigned)physical,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (physical != EXPECTED_PSRAM) {
        ESP_LOGE(TAG, "[FAIL] PSRAM size mismatch: expected %u bytes", EXPECTED_PSRAM);
        return false;
    }
    /* Leave a small allocator margin; only test memory owned by this task. */
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t bytes = largest > 8192 ? (largest - 4096) & ~(size_t)4095 : 0;
    uint32_t *memory = bytes ? heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
    if (!memory) {
        ESP_LOGE(TAG, "[FAIL] Cannot allocate a PSRAM test region");
        return false;
    }
    s_psram_bytes = bytes;
    bool pass = memory_check(memory, bytes, "PSRAM");
    heap_caps_free(memory);
    ESP_LOGI(TAG, "[%s] PSRAM: %u / %u physical bytes tested; allocator-owned region only",
             pass ? "PASS" : "FAIL", (unsigned)bytes, (unsigned)physical);
    return pass;
}

static bool flash_check_buffer(const uint8_t *actual, const uint8_t *expected,
                               size_t bytes, size_t offset)
{
    if (memcmp(actual, expected, bytes) == 0) return true;
    for (size_t i = 0; i < bytes; ++i) {
        if (actual[i] != expected[i]) {
            ESP_LOGE(TAG, "[FAIL] Flash offset=0x%zx got=%02X expected=%02X",
                     FLASH_TEST_OFFSET + offset + i, actual[i], expected[i]);
            break;
        }
    }
    return false;
}

static bool test_flash(void)
{
    uint32_t physical = 0, available = 0, jedec_id = 0;
    if (!checked(esp_flash_get_physical_size(NULL, &physical), "Flash physical size query") ||
        !checked(esp_flash_get_size(NULL, &available), "Flash configured size query") ||
        !checked(esp_flash_read_id(NULL, &jedec_id), "Flash JEDEC ID")) return false;
    ESP_LOGI(TAG, "Flash physical=%" PRIu32 " configured=%" PRIu32 " bytes; JEDEC=0x%06" PRIx32,
             physical, available, jedec_id);
    if (physical != EXPECTED_FLASH || available != EXPECTED_FLASH) {
        ESP_LOGE(TAG, "[FAIL] Flash capacity mismatch");
        return false;
    }
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "board_test");
    if (!part || part->address != FLASH_TEST_OFFSET || part->size != FLASH_TEST_SIZE || part->encrypted) {
        ESP_LOGE(TAG, "[FAIL] Missing/mismatched disposable board_test partition; no erase performed");
        return false;
    }
    /* Driver buffers must stay in internal RAM while external Flash cache is off. */
    uint8_t *write_buf = heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    uint8_t *read_buf = heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    bool pass = false;
    if (!write_buf || !read_buf) {
        ESP_LOGE(TAG, "[FAIL] No internal memory for Flash buffers");
        goto cleanup;
    }
    ESP_LOGI(TAG, "Flash R/W test uses ONLY board_test at 0x%06" PRIx32 " (64 KiB)", part->address);
    for (unsigned phase = 0; phase < 2; ++phase) {
        if (!checked(esp_partition_erase_range(part, 0, part->size), "Flash test erase")) goto cleanup;
        memset(write_buf, 0xFF, 4096);
        for (size_t offset = 0; offset < part->size; offset += 4096) {
            if (!checked(esp_partition_read(part, offset, read_buf, 4096), "Flash erased read") ||
                !flash_check_buffer(read_buf, write_buf, 4096, offset)) goto cleanup;
        }
        /* Write ALL pages before reading so address aliasing is detectable. */
        for (size_t offset = 0; offset < part->size; offset += 4096) {
            for (size_t i = 0; i < 4096; ++i) {
                uint32_t address = part->address + offset + i;
                uint8_t value = (address * 73U) ^ (address >> 8) ^ (address >> 16) ^ 0xA5U;
                write_buf[i] = phase ? (uint8_t)~value : value;
            }
            if (!checked(esp_partition_write(part, offset, write_buf, 4096), "Flash test write")) goto cleanup;
            vTaskDelay(1);
        }
        for (size_t offset = 0; offset < part->size; offset += 4096) {
            for (size_t i = 0; i < 4096; ++i) {
                uint32_t address = part->address + offset + i;
                uint8_t value = (address * 73U) ^ (address >> 8) ^ (address >> 16) ^ 0xA5U;
                write_buf[i] = phase ? (uint8_t)~value : value;
            }
            if (!checked(esp_partition_read(part, offset, read_buf, 4096), "Flash test read") ||
                !flash_check_buffer(read_buf, write_buf, 4096, offset)) goto cleanup;
            vTaskDelay(1);
        }
        ESP_LOGI(TAG, "Flash pattern %u/2 OK", phase + 1);
    }
    pass = true;
cleanup:
    heap_caps_free(write_buf);
    heap_caps_free(read_buf);
    ESP_LOGI(TAG, "[%s] Flash: capacity + last 64 KiB erase/write/read", pass ? "PASS" : "FAIL");
    return pass;
}

static void print_temperature(void)
{
    if (!s_temperature) return;
    float temperature = 0;
    if (checked(temperature_sensor_get_celsius(s_temperature, &temperature), "Temperature read")) {
        ESP_LOGI(TAG, "[INFO] Chip temperature %.1f C (on-chip, not ambient)", temperature);
    }
}

void hardware_tests_run(void)
{
    s_cpu_pass = test_cpu();
    s_ram_pass = test_internal_ram();
    s_psram_pass = test_psram();
    s_flash_pass = test_flash();
    print_temperature();
    hardware_tests_print_status();
}

void hardware_tests_print_status(void)
{
    ESP_LOGI(TAG, "======= BASIC HARDWARE RESULT =======");
    ESP_LOGI(TAG, "CPU=%s RAM=%s (%" PRIu32 " B) PSRAM=%s (%" PRIu32 " B) Flash=%s",
             s_cpu_pass ? "PASS" : "FAIL", s_ram_pass ? "PASS" : "FAIL", s_ram_bytes,
             s_psram_pass ? "PASS" : "FAIL", s_psram_bytes, s_flash_pass ? "PASS" : "FAIL");
    ESP_LOGI(TAG, "RGB=%s; BOOT=%s (%" PRIu32 " presses); GPIO12/13=opt-in command g",
             s_rgb_ready ? "MANUAL: inspect four colors" : "FAIL",
             s_boot_ready ? (s_boot_presses ? "PASS" : "WAIT: press and release button") : "FAIL", s_boot_presses);
    ESP_LOGI(TAG, "Power LED, RST, USB connectors and other header joints require manual checks");
}

void hardware_tests_poll(void)
{
    static int candidate = -1, stable = -1;
    static int64_t changed_at, last_rgb;
    static unsigned color;
    int64_t now = esp_timer_get_time();
    if (s_boot_ready) {
        int level = gpio_get_level(BOOT_GPIO);
        if (level != candidate) {
            candidate = level;
            changed_at = now;
        }
        if (candidate != stable && now - changed_at >= 40000) {
            stable = candidate;
            if (stable) {
                if (s_boot_pending) {
                    ++s_boot_presses;
                    ESP_LOGI(TAG, "[PASS] BOOT pressed and released, GPIO0 low->high, count=%" PRIu32,
                             s_boot_presses);
                    s_boot_pending = false;
                }
                s_boot_seen_idle = true;
            } else if (s_boot_seen_idle) {
                s_boot_pending = true;
                ESP_LOGI(TAG, "[SEEN] BOOT pressed, GPIO0 low; release to complete check");
            } else {
                ESP_LOGW(TAG, "[WAIT] GPIO0 initially low; release BOOT and check for a short");
            }
        }
    }
    if (s_rgb_ready && now - last_rgb >= 1000000) {
        const uint8_t colors[4][3] = {{12, 0, 0}, {0, 12, 0}, {0, 0, 12}, {8, 8, 8}};
        rgb_set(colors[color][0], colors[color][1], colors[color][2]);
        color = (color + 1) % 4;
        last_rgb = now;
    }
}

void hardware_tests_gpio_loopback(void)
{
    const gpio_num_t pins[2] = {GPIO_NUM_12, GPIO_NUM_13};
    bool pass = true;
    ESP_LOGI(TAG, "GPIO test: user must connect GPIO12 <-> GPIO13 (suggest 1k resistor)");
    for (unsigned direction = 0; direction < 2 && pass; ++direction) {
        gpio_num_t output = pins[direction], input = pins[1 - direction];
        /* Input bias opposite to output detects a missing/open jumper. */
        pass = checked(gpio_reset_pin(input), "GPIO loopback reset input") &&
               checked(gpio_reset_pin(output), "GPIO loopback reset output") &&
               checked(gpio_set_direction(input, GPIO_MODE_INPUT), "GPIO loopback input") &&
               checked(gpio_set_level(output, 0), "GPIO loopback initial level") &&
               checked(gpio_set_direction(output, GPIO_MODE_OUTPUT), "GPIO loopback output");
        for (unsigned cycle = 0; cycle < 4 && pass; ++cycle) {
            int expected = cycle & 1U;
            pass = checked(gpio_set_pull_mode(input, expected ? GPIO_PULLDOWN_ONLY : GPIO_PULLUP_ONLY),
                           "GPIO loopback bias") && checked(gpio_set_level(output, expected), "GPIO loopback level");
            vTaskDelay(pdMS_TO_TICKS(10));
            int actual = gpio_get_level(input);
            if (actual != expected) {
                ESP_LOGE(TAG, "[FAIL] GPIO%d -> GPIO%d: expected=%d actual=%d; check jumper/solder",
                         output, input, expected, actual);
                pass = false;
            }
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        checked(gpio_reset_pin(pins[i]), "GPIO loopback cleanup reset");
        checked(gpio_set_direction(pins[i], GPIO_MODE_INPUT), "GPIO loopback cleanup input");
        checked(gpio_set_pull_mode(pins[i], GPIO_FLOATING), "GPIO loopback cleanup bias");
    }
    ESP_LOGI(TAG, "[%s] GPIO12/13 bidirectional loopback (other pins are untested)", pass ? "PASS" : "FAIL");
}

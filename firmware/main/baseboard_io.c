#include "baseboard_io.h"
#include "voice_input.h"
#include "speaker_output.h"
#include "camera_preview.h"
#include "wake_voice.h"
#include "mic_dsp.h"
#include "xiaozhi_chat.h"
#include "tft_demo.h"
#include <stdio.h>
#include <string.h>
#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_mcp;
static SemaphoreHandle_t s_lock;
static struct {
    bool present, typec_present, retry, diagnostic, ptt;
    unsigned errors, recoveries, irq_count, raw_a, raw_b, led_mask, keys, ptt_presses, counts[6];
    char last_key[32], hint[192];
    int64_t test_start;
} s;

static esp_err_t write_register(uint8_t address, uint8_t value)
{
    uint8_t data[] = {address, value};
    return i2c_master_transmit(s_mcp, data, sizeof(data), 30);
}
static esp_err_t read_registers(uint8_t address, uint8_t *values, size_t count)
{
    return i2c_master_transmit_receive(s_mcp, &address, 1, values, count, 30);
}

static esp_err_t configure_mcp(void)
{
    /* Dedicated bus: no access to the TUSB320 except a read-only address probe. */
    esp_err_t err = i2c_master_probe(s_bus, 0x20, 30);
    if (err != ESP_OK) return err;
    /* Known reset state BANK=0. Repeated initialization also remains BANK=0. */
    const uint8_t settings[][2] = {
        {0x0A, 0x44}, /* MIRROR + open drain, active low; BANK=0 */
        {0x14, 0x00}, {0x15, 0x0F}, /* Set LED outputs OFF before direction */
        {0x00, 0x7F}, {0x01, 0x70}, /* Six keys; four LEDs. A7/B7 outputs, unused. */
        {0x02, 0x00}, {0x03, 0x00}, /* No input polarity inversion */
        {0x0C, 0x7F}, {0x0D, 0x70},
        {0x08, 0x00}, {0x09, 0x00}, /* Interrupt on change */
        {0x04, 0x3F}, {0x05, 0x00},
    };
    for (unsigned i = 0; i < sizeof(settings)/sizeof(settings[0]); ++i) {
        err = write_register(settings[i][0], settings[i][1]);
        if (err != ESP_OK) return err;
    }
    uint8_t direction[2], captures[2], latch;
    if ((err = read_registers(0x00, direction, 2)) != ESP_OK ||
        (err = read_registers(0x15, &latch, 1)) != ESP_OK ||
        (err = read_registers(0x10, captures, 2)) != ESP_OK) return err;
    if (direction[0] != 0x7F || direction[1] != 0x70 || (latch & 15) != 15) return ESP_ERR_INVALID_RESPONSE;
    bool typec = i2c_master_probe(s_bus, 0x47, 30) == ESP_OK;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.typec_present = typec; s.test_start = esp_timer_get_time(); ++s.recoveries;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

static void key_pressed(unsigned index)
{
    static const char *labels[] = {"SW4 / GPA0", "SW5 / GPA1", "SW6 / GPA2", "SW7 / GPA3", "SW8 / GPA4", "SW9 / GPA5"};
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ++s.counts[index]; snprintf(s.last_key, sizeof(s.last_key), "%s", labels[index]);
    if (index == 0 || index == 1 || index == 3) s.diagnostic = false;
    xSemaphoreGive(s_lock);
    if (index == 0 || index == 1) speaker_output_adjust_volume(index == 0 ? 10 : -10);
    else if (index == 3) tft_demo_page(1);
    else if (index == 2) {
        voice_input_toggle_mute();
        xSemaphoreTake(s_lock, portMAX_DELAY); s.diagnostic = true; xSemaphoreGive(s_lock);
    } else if (index == 4) {
        xSemaphoreTake(s_lock, portMAX_DELAY); s.diagnostic = false; xSemaphoreGive(s_lock);
        if (wake_voice_toggle() != ESP_OK) tft_demo_show_text("语音模式未切换", "检查麦克风开关和底板状态。\n\n手机网页可查看唤醒错误。\nPTT1 仍可按住说话。");
    } else if (index == 5) {
        xSemaphoreTake(s_lock, portMAX_DELAY); s.diagnostic = false; xSemaphoreGive(s_lock);
        if (camera_preview_action("camera_toggle") != ESP_OK)
            tft_demo_show_text("摄像头尚未开启", "请检查底板 Type-C 供电。\n\n摄像头插入底板 USB-A。\n核心板 USB2 留空。\n\n手机网页可查看识别状态。");
    }
}

static void show_diagnostics(void)
{
    unsigned counts[6], keys, leds; char key[32];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(counts, s.counts, sizeof(counts)); keys = s.keys; leds = s.led_mask;
    snprintf(key, sizeof(key), "%s", s.last_key);
    xSemaphoreGive(s_lock);
    char text[640];
    snprintf(text, sizeof(text), "MCP23017：0x20 已连接\n麦克风：%s\n\nSW4：%u 次（音量加）\nSW5：%u 次（音量减）\nSW6：%u 次（麦克风开关）\nSW7：%u 次（下一页）\nSW8：%u 次（语音模式）\nSW9：%u 次（摄像头开关）\n\n当前按键：0x%02X\nLED 点亮：0x%X\n最后按键：%s\n\n按住 PTT1 实时说话，松开结束。\n播报时可按 PTT1 打断。",
             voice_input_muted() ? "已禁用" : "已启用", counts[0], counts[1], counts[2], counts[3], counts[4], counts[5], keys, leds, key);
    tft_demo_show_text("底板按键测试", text);
}

static void board_task(void *argument)
{
    (void)argument;
    key_debounce_t keys[6] = {0}, ptt = {0};
    int64_t retry_at = 0, display_at = 0;
    bool was_irq_low = false;
    unsigned written_leds = 255;
    for (;;) {
        int64_t now = esp_timer_get_time();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool present = s.present, retry = s.retry;
        s.retry = false;
        xSemaphoreGive(s_lock);
        if (retry) { present = false; retry_at = 0; }
        if (!present && now >= retry_at) {
            esp_err_t err = configure_mcp();
            present = err == ESP_OK;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s.present = present;
            snprintf(s.hint, sizeof(s.hint), "%s", present ? "MCP23017 寄存器读写核对通过；上电自动逐个测试四灯。" : "未检测到 MCP23017：检查底板 Type-C 供电、3.3V、复位脚和 SDA/SCL 焊接。");
            xSemaphoreGive(s_lock);
            voice_input_power(present);
            speaker_output_power(present);
            camera_preview_power(present);
            retry_at = now + 2000000;
            written_leds = 255;
            memset(keys, 0, sizeof(keys));
        }
        if (present) {
            uint8_t direction[2], input[2];
            /* Detect the carrier's MCP_RST1 reset, which otherwise leaves LEDs as inputs. */
            esp_err_t err = read_registers(0x00, direction, 2);
            if (err == ESP_OK && (direction[0] != 0x7F || direction[1] != 0x70)) err = ESP_ERR_INVALID_STATE;
            bool irq_low = !gpio_get_level(GPIO_NUM_17);
            if (err == ESP_OK) err = read_registers(0x12, input, 2); /* Clears port interrupts. */
            if (err != ESP_OK) {
                xSemaphoreTake(s_lock, portMAX_DELAY); s.present = false; ++s.errors; xSemaphoreGive(s_lock);
                voice_input_power(false); retry_at = 0; present = false;
                speaker_output_power(false);
                camera_preview_power(false);
            } else {
                unsigned pressed = (~input[0]) & 0x3F;
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s.raw_a = input[0]; s.raw_b = input[1]; s.keys = pressed;
                if (irq_low && !was_irq_low) ++s.irq_count;
                xSemaphoreGive(s_lock);
                was_irq_low = irq_low;
                for (unsigned i = 0; i < 6; ++i)
                    if (key_debounce_update(&keys[i], (pressed & (1U << i)) != 0, 2) && keys[i].stable) key_pressed(i);
                bool wifi, busy, answering;
                xiaozhi_chat_flags(&wifi, &busy, &answering);
                unsigned leds = (wifi ? 1 : 0) | (voice_input_recording() ? 2 : 0) | (speaker_output_playing() ? 4 : 0) | (camera_preview_live() ? 8 : 0);
                xSemaphoreTake(s_lock, portMAX_DELAY);
                if (busy) s.diagnostic = false;
                if (s.test_start && now - s.test_start < 2400000) leds = 1U << ((now - s.test_start) / 300000 % 4);
                else s.test_start = 0;
                s.led_mask = leds;
                bool diagnostic = s.diagnostic;
                xSemaphoreGive(s_lock);
                if (written_leds != leds) {
                    if (write_register(0x15, (~leds) & 0x0F) == ESP_OK) written_leds = leds;
                    else { xSemaphoreTake(s_lock, portMAX_DELAY); s.present = false; ++s.errors; xSemaphoreGive(s_lock); voice_input_power(false); speaker_output_power(false); camera_preview_power(false); }
                }
                if (diagnostic && !busy && now >= display_at) { show_diagnostics(); display_at = now + 1000000; }
            }
        }
        bool pressed = !gpio_get_level(GPIO_NUM_1);
        if (key_debounce_update(&ptt, pressed, 2)) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s.ptt = ptt.stable;
            if (ptt.stable) { ++s.ptt_presses; s.diagnostic = false; snprintf(s.last_key, sizeof(s.last_key), "PTT1 / GPIO1"); }
            xSemaphoreGive(s_lock);
            esp_err_t err = voice_input_auto_recording() ? ESP_OK : voice_input_record(ptt.stable);
            if (ptt.stable && err != ESP_OK)
                tft_demo_show_text("录音尚未开始", "检查底板供电、MCP23017 和 Wi-Fi。\n\n播放时可按 PTT1 打断；其他处理中请稍候。\n\n若麦克风已禁用，按 SW6 恢复。\n\n手机网页可查看详细状态。");
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

esp_err_t baseboard_io_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;
    snprintf(s.hint, sizeof(s.hint), "正在检查底板 I2C……");
    gpio_config_t inputs = {.pin_bit_mask = (1ULL << GPIO_NUM_1) | (1ULL << GPIO_NUM_17),
        .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    esp_err_t err = gpio_config(&inputs);
    if (err != ESP_OK) return err;
    i2c_master_bus_config_t bus = {.i2c_port = I2C_NUM_0, .sda_io_num = GPIO_NUM_8,
        .scl_io_num = GPIO_NUM_18, .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = false};
    err = i2c_new_master_bus(&bus, &s_bus);
    if (err != ESP_OK) return err;
    i2c_device_config_t device = {.dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x20, .scl_speed_hz = 100000};
    err = i2c_master_bus_add_device(s_bus, &device, &s_mcp);
    if (err != ESP_OK) return err;
    return xTaskCreate(board_task, "baseboard_io", 4096, NULL, 2, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void baseboard_io_add_state(cJSON *root)
{
    cJSON *board = cJSON_AddObjectToObject(root, "baseboard");
    if (!s_lock) { cJSON_AddBoolToObject(board, "present", false); return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    cJSON_AddBoolToObject(board, "present", s.present);
    cJSON_AddBoolToObject(board, "typec_present", s.typec_present);
    cJSON_AddStringToObject(board, "hint", s.hint);
    cJSON_AddStringToObject(board, "last_key", s.last_key);
    cJSON_AddNumberToObject(board, "pressed_keys", s.keys);
    cJSON_AddBoolToObject(board, "ptt_pressed", s.ptt);
    cJSON_AddNumberToObject(board, "ptt_presses", s.ptt_presses);
    cJSON_AddNumberToObject(board, "led_mask", s.led_mask);
    cJSON_AddNumberToObject(board, "interrupt_count", s.irq_count);
    cJSON_AddNumberToObject(board, "errors", s.errors);
    cJSON_AddNumberToObject(board, "initializations", s.recoveries);
    cJSON_AddBoolToObject(board, "typec_irq_low", !(s.raw_b & 16));
    cJSON_AddBoolToObject(board, "power_fault_low", !(s.raw_b & 32));
    cJSON_AddBoolToObject(board, "diagnostic_screen", s.diagnostic);
    cJSON_AddBoolToObject(board, "led_test_active", s.test_start != 0);
    cJSON *counts = cJSON_AddArrayToObject(board, "key_counts");
    for (unsigned i = 0; i < 6; ++i) cJSON_AddItemToArray(counts, cJSON_CreateNumber(s.counts[i]));
    xSemaphoreGive(s_lock);
    cJSON_AddNumberToObject(board, "address", 0x20);
    voice_input_add_state(root);
}

esp_err_t baseboard_io_action(const char *action)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (!strcmp(action, "led_test")) { if (s.present) s.test_start = esp_timer_get_time(); else err = ESP_ERR_INVALID_STATE; }
    else if (!strcmp(action, "diagnostic")) s.diagnostic = true;
    else if (!strcmp(action, "retry")) s.retry = true;
    else err = ESP_ERR_INVALID_ARG;
    xSemaphoreGive(s_lock);
    return err;
}

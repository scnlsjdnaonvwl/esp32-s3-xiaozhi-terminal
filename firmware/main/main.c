#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "rgb_control.h"
#include "tft_demo.h"
#include "baseboard_io.h"
#include "voice_input.h"
#include "wake_voice.h"
#include "crash_diagnostics.h"
#include "speaker_output.h"
#include "camera_preview.h"
#include "xiaozhi_chat.h"
#include "chat_text.h"
#include "cJSON.h"
#include "mail_bridge.h"

static const char *TAG = "RGB_WEB";
static portMUX_TYPE s_network_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_wifi_started, s_wifi_connected, s_wifi_connecting;
static int64_t s_retry_at;
static char s_ip[16] = "0.0.0.0";
static httpd_handle_t s_server;
extern const unsigned char index_html_start[] asm("_binary_index_html_start");
extern const unsigned char index_html_end[] asm("_binary_index_html_end");
extern const unsigned char chat_html_start[] asm("_binary_chat_html_start");
extern const unsigned char chat_html_end[] asm("_binary_chat_html_end");

static void no_cache(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
}

static esp_err_t reject_request(httpd_req_t *req, const char *status, const char *json)
{
    /* Drain modest rejected bodies before closing, so TCP does not discard
     * the useful HTTP error response with a reset caused by unread data. */
    if (req->content_len && req->content_len <= 8192) {
        char discard[256];
        for (;;) {
            int count = httpd_req_recv(req, discard, sizeof(discard));
            if (count <= 0) break;
        }
    }
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Connection", "close");
    no_cache(req);
    httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    /* Close the socket as rejected requests may have an unread body. */
    return ESP_FAIL;
}

static esp_err_t send_state(httpd_req_t *req)
{
    rgb_state_t led;
    rgb_control_get(&led);
    char ip[sizeof(s_ip)];
    portENTER_CRITICAL(&s_network_lock);
    bool connected = s_wifi_connected;
    memcpy(ip, s_ip, sizeof(ip));
    portEXIT_CRITICAL(&s_network_lock);
    wifi_ap_record_t ap;
    int rssi = 0;
    if (connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) rssi = ap.rssi;
    char body[384];
    int length = snprintf(body, sizeof(body),
        "{\"on\":%s,\"r\":%u,\"g\":%u,\"b\":%u,\"brightness\":%u,"
        "\"ip\":\"%s\",\"rssi\":%d,\"uptime_s\":%" PRId64 ",\"gpio\":48,"
        "\"wifi_connected\":%s,\"boot_presses\":%" PRIu32 ",\"web_changes\":%" PRIu32 ",\"ai_changes\":%" PRIu32 "}",
        led.on ? "true" : "false", led.r, led.g, led.b, led.brightness, ip, rssi,
        esp_timer_get_time() / 1000000, connected ? "true" : "false",
        led.boot_presses, led.web_changes, led.ai_changes);
    if (length < 0 || (size_t)length >= sizeof(body)) return ESP_FAIL;
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    no_cache(req);
    return httpd_resp_send(req, body, length);
}

static esp_err_t rgb_page_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    no_cache(req);
    return httpd_resp_send(req, (const char *)index_html_start, index_html_end - index_html_start - 1);
}

static esp_err_t index_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    no_cache(req);
    return httpd_resp_send(req, (const char *)chat_html_start, chat_html_end - chat_html_start - 1);
}

static esp_err_t chat_state_handler(httpd_req_t *req)
{
    char *body = xiaozhi_chat_state_json();
    if (!body) return reject_request(req, "503 Service Unavailable", "{\"error\":\"设备内存不足\"}");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    no_cache(req);
    esp_err_t err = httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    free(body);
    return err;
}

static esp_err_t chat_post_handler(httpd_req_t *req)
{
    if (!req->content_len || req->content_len >= 4096)
        return reject_request(req, "413 Content Too Large", "{\"error\":\"请发送小于 4096 字节的 JSON\"}");
    char type[64];
    if (httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK ||
        strncmp(type, "application/json", 16) || (type[16] && type[16] != ';'))
        return reject_request(req, "415 Unsupported Media Type", "{\"error\":\"请使用 application/json\"}");
    char *body = malloc(req->content_len + 1);
    if (!body) return reject_request(req, "503 Service Unavailable", "{\"error\":\"设备内存不足\"}");
    size_t received = 0;
    while (received < req->content_len) {
        int count = httpd_req_recv(req, body + received, req->content_len - received);
        if (count <= 0) { free(body); return reject_request(req, "408 Request Timeout", "{\"error\":\"请求不完整\"}"); }
        received += count;
    }
    body[received] = 0;
    cJSON *root = NULL;
    if (!memchr(body, 0, received) && chat_utf8_valid(body)) root = cJSON_ParseWithOpts(body, NULL, true);
    free(body);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return reject_request(req, "400 Bad Request", "{\"error\":\"JSON 格式不正确\"}");
    }
    esp_err_t err = ESP_OK;
    if (!strcmp(req->uri, "/api/chat/send")) {
        cJSON *message = cJSON_GetObjectItemCaseSensitive(root, "message");
        err = cJSON_IsString(message) ? xiaozhi_chat_submit(message->valuestring) : ESP_ERR_INVALID_ARG;
    } else if (!strcmp(req->uri, "/api/chat/page")) {
        cJSON *direction = cJSON_GetObjectItemCaseSensitive(root, "direction");
        if (!cJSON_IsString(direction) || (strcmp(direction->valuestring, "next") && strcmp(direction->valuestring, "prev")))
            err = ESP_ERR_INVALID_ARG;
        else tft_demo_page(!strcmp(direction->valuestring, "prev") ? -1 : 1);
    } else if (!strcmp(req->uri, "/api/chat/reset")) err = xiaozhi_chat_action("reset");
    else if (!strcmp(req->uri, "/api/chat/retry")) err = xiaozhi_chat_action("retry");
    else if (!strcmp(req->uri, "/api/chat/demo")) err = xiaozhi_chat_action("demo");
    else if (!strcmp(req->uri, "/api/board/action")) {
        cJSON *action = cJSON_GetObjectItemCaseSensitive(root, "action");
        if (!cJSON_IsString(action)) err = ESP_ERR_INVALID_ARG;
        else if (!strcmp(action->valuestring, "mic_start")) err = voice_input_record(true);
        else if (!strcmp(action->valuestring, "mic_stop")) err = voice_input_record(false);
        else if (!strcmp(action->valuestring, "mic_cancel")) xiaozhi_chat_cancel_turn();
        else if (!strcmp(action->valuestring, "mic_mute")) voice_input_toggle_mute();
        else if (!strcmp(action->valuestring, "wake_on")) err = wake_voice_set_enabled(true);
        else if (!strcmp(action->valuestring, "wake_off")) err = wake_voice_set_enabled(false);
        else if (!strcmp(action->valuestring, "wake_toggle")) err = wake_voice_toggle();
        else if (!strcmp(action->valuestring, "speaker_test")) {
            err = xiaozhi_chat_test_speaker();
        }
        else if (!strcmp(action->valuestring, "speaker_mute")) speaker_output_toggle_mute();
        else if (!strcmp(action->valuestring, "speaker_volume")) {
            cJSON *volume = cJSON_GetObjectItemCaseSensitive(root, "volume");
            err = cJSON_IsNumber(volume) && volume->valuedouble >= 0 && volume->valuedouble <= 100 &&
                volume->valuedouble == volume->valueint
                ? speaker_output_set_volume(volume->valueint) : ESP_ERR_INVALID_ARG;
        }
        else if (!strncmp(action->valuestring, "camera_", 7)) err = camera_preview_action(action->valuestring);
        else err = baseboard_io_action(action->valuestring);
    }
    else err = ESP_ERR_INVALID_ARG;
    cJSON_Delete(root);
    if (err == ESP_ERR_INVALID_ARG)
        return reject_request(req, "400 Bad Request", "{\"error\":\"问题、翻页方向或底板操作参数不正确\"}");
    if (err == ESP_ERR_INVALID_STATE)
        return reject_request(req, "409 Conflict", "{\"error\":\"请检查底板供电、设备联网绑定、麦克风开关，并等待当前回答结束\"}");
    if (err != ESP_OK)
        return reject_request(req, "503 Service Unavailable", "{\"error\":\"设备暂时忙，请稍后重试\"}");
    httpd_resp_set_status(req, "202 Accepted");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    no_cache(req);
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static void skip_json_space(const char **cursor)
{
    while (**cursor == ' ' || **cursor == '\t' || **cursor == '\r' || **cursor == '\n') ++*cursor;
}

/* Strict parser for this fixed five-field schema; no external JSON component. */
static bool parse_rgb(const char *body, rgb_state_t *state)
{
    const char *p = body;
    unsigned seen = 0;
    skip_json_space(&p);
    if (*p++ != '{') return false;
    for (;;) {
        skip_json_space(&p);
        if (*p++ != '"') return false;
        char key[12] = {0};
        unsigned key_len = 0;
        while (*p && *p != '"') {
            if (key_len >= sizeof(key) - 1 || *p < 'a' || *p > 'z') return false;
            key[key_len++] = *p++;
        }
        if (*p++ != '"') return false;
        unsigned field;
        if (!strcmp(key, "on")) field = 0;
        else if (!strcmp(key, "r")) field = 1;
        else if (!strcmp(key, "g")) field = 2;
        else if (!strcmp(key, "b")) field = 3;
        else if (!strcmp(key, "brightness")) field = 4;
        else return false;
        if (seen & (1U << field)) return false;
        seen |= 1U << field;
        skip_json_space(&p);
        if (*p++ != ':') return false;
        skip_json_space(&p);
        if (field == 0) {
            if (!strncmp(p, "true", 4)) { state->on = true; p += 4; }
            else if (!strncmp(p, "false", 5)) { state->on = false; p += 5; }
            else return false;
        } else {
            if (*p < '0' || *p > '9') return false;
            if (*p == '0' && p[1] >= '0' && p[1] <= '9') return false;
            unsigned value = 0, limit = field == 4 ? 100 : 255;
            do {
                value = value * 10 + (unsigned)(*p++ - '0');
                if (value > limit) return false;
            } while (*p >= '0' && *p <= '9');
            if (field == 1) state->r = value;
            else if (field == 2) state->g = value;
            else if (field == 3) state->b = value;
            else state->brightness = value;
        }
        skip_json_space(&p);
        if (*p == '}') { ++p; break; }
        if (*p++ != ',') return false;
    }
    skip_json_space(&p);
    return seen == 31 && *p == '\0';
}

static esp_err_t rgb_handler(httpd_req_t *req)
{
    if (!req->content_len || req->content_len >= 256) {
        return reject_request(req, "413 Content Too Large", "{\"error\":\"Expected a small RGB settings object\"}");
    }
    char type[64];
    if (httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK ||
        strncmp(type, "application/json", 16) || (type[16] != '\0' && type[16] != ';')) {
        return reject_request(req, "415 Unsupported Media Type", "{\"error\":\"Use application/json\"}");
    }
    char body[256];
    size_t received = 0;
    while (received < req->content_len) {
        int count = httpd_req_recv(req, body + received, req->content_len - received);
        if (count <= 0) {
            return reject_request(req, "408 Request Timeout", "{\"error\":\"Incomplete request body\"}");
        }
        received += count;
    }
    if (memchr(body, '\0', received)) {
        return reject_request(req, "400 Bad Request", "{\"error\":\"Invalid RGB settings\"}");
    }
    body[received] = '\0';
    rgb_state_t state = {0};
    if (!parse_rgb(body, &state)) {
        return reject_request(req, "400 Bad Request", "{\"error\":\"Require on:boolean, r/g/b:0..255, brightness:0..100\"}");
    }
    esp_err_t err = rgb_control_set(&state);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RGB write failed: %s", esp_err_to_name(err));
        return reject_request(req, "500 Internal Server Error", "{\"error\":\"RGB hardware write failed\"}");
    }
    return send_state(req);
}

static esp_err_t next_handler(httpd_req_t *req)
{
    if (req->content_len) return reject_request(req, "400 Bad Request", "{\"error\":\"Send an empty body\"}");
    if (rgb_control_next(false) != ESP_OK) {
        return reject_request(req, "500 Internal Server Error", "{\"error\":\"RGB hardware write failed\"}");
    }
    return send_state(req);
}

static esp_err_t favicon_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static bool start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.max_uri_handlers = 16;
    config.max_open_sockets = 5;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 3;
    config.send_wait_timeout = 3;
    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP server start failed: %s", esp_err_to_name(err));
        return false;
    }
    const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = index_handler},
        {.uri = "/rgb", .method = HTTP_GET, .handler = rgb_page_handler},
        {.uri = "/api/chat/state", .method = HTTP_GET, .handler = chat_state_handler},
        {.uri = "/api/mail/bridge", .method = HTTP_POST, .handler = mail_bridge_handler},
        {.uri = "/api/chat/send", .method = HTTP_POST, .handler = chat_post_handler},
        {.uri = "/api/chat/reset", .method = HTTP_POST, .handler = chat_post_handler},
        {.uri = "/api/chat/retry", .method = HTTP_POST, .handler = chat_post_handler},
        {.uri = "/api/chat/demo", .method = HTTP_POST, .handler = chat_post_handler},
        {.uri = "/api/chat/page", .method = HTTP_POST, .handler = chat_post_handler},
        {.uri = "/api/board/action", .method = HTTP_POST, .handler = chat_post_handler},
        {.uri = "/api/state", .method = HTTP_GET, .handler = send_state},
        {.uri = "/api/rgb", .method = HTTP_POST, .handler = rgb_handler},
        {.uri = "/api/next-color", .method = HTTP_POST, .handler = next_handler},
        {.uri = "/favicon.ico", .method = HTTP_GET, .handler = favicon_handler},
    };
    for (unsigned i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        err = httpd_register_uri_handler(s_server, &routes[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Register %s failed: %s", routes[i].uri, esp_err_to_name(err));
            httpd_stop(s_server);
            s_server = NULL;
            return false;
        }
    }
    ESP_LOGI(TAG, "RGB web server ready on HTTP port 80");
    return true;
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        portENTER_CRITICAL(&s_network_lock);
        s_wifi_started = true;
        s_retry_at = 0;
        portEXIT_CRITICAL(&s_network_lock);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = data;
        portENTER_CRITICAL(&s_network_lock);
        s_wifi_connected = false;
        s_wifi_connecting = false;
        s_retry_at = esp_timer_get_time() + 5000000;
        memcpy(s_ip, "0.0.0.0", sizeof("0.0.0.0"));
        portEXIT_CRITICAL(&s_network_lock);
        ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%u); retry in 5 s. Check 2.4 GHz SSID/password if repeated.", event->reason);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        char ip[16] = {0};
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&event->ip_info.ip));
        portENTER_CRITICAL(&s_network_lock);
        s_wifi_connected = true;
        s_wifi_connecting = false;
        memcpy(s_ip, ip, sizeof(s_ip));
        portEXIT_CRITICAL(&s_network_lock);
        ESP_LOGI(TAG, "Wi-Fi connected. Open on the same LAN: http://%s/", ip);
    }
}

static bool start_wifi(void)
{
    const char *ssid = CONFIG_APP_WIFI_SSID, *password = CONFIG_APP_WIFI_PASSWORD;
    size_t ssid_len = strlen(ssid), password_len = strlen(password);
    if (!ssid_len) {
        ESP_LOGW(TAG, "Wi-Fi SSID is empty. Set APP_WIFI_SSID / APP_WIFI_PASSWORD in menuconfig -> Wi-Fi and RGB web control.");
        ESP_LOGI(TAG, "BOOT local RGB control remains available.");
        return false;
    }
    bool valid = ssid_len <= 32 && (password_len == 0 || (password_len >= 8 && password_len <= 64));
    if (password_len == 64) {
        for (size_t i = 0; i < 64; ++i) valid &= isxdigit((unsigned char)password[i]) != 0;
    }
    if (!valid) {
        ESP_LOGE(TAG, "Invalid Wi-Fi settings: SSID 1..32 bytes; password empty, 8..63 bytes, or 64 hex digits.");
        return false;
    }
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL));
    wifi_config_t config = {0};
    memcpy(config.sta.ssid, ssid, ssid_len);
    memcpy(config.sta.password, password, password_len);
    config.sta.threshold.authmode = WIFI_AUTH_OPEN;
    config.sta.pmf_cfg.capable = true;
    config.sta.pmf_cfg.required = false;
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    return true;
}

static void poll_wifi(void)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_network_lock);
    bool connect = s_wifi_started && !s_wifi_connected && !s_wifi_connecting && now >= s_retry_at;
    if (connect) s_wifi_connecting = true;
    portEXIT_CRITICAL(&s_network_lock);
    if (!connect) return;
    ESP_LOGI(TAG, "Connecting to configured 2.4 GHz Wi-Fi...");
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        portENTER_CRITICAL(&s_network_lock);
        s_wifi_connecting = false;
        s_retry_at = now + 5000000;
        portEXIT_CRITICAL(&s_network_lock);
        ESP_LOGW(TAG, "Wi-Fi connect failed: %s", esp_err_to_name(err));
    }
}

static void poll_boot(void)
{
    static int candidate = -1, stable = -1;
    static int64_t changed_at;
    static bool seen_idle, pending;
    int64_t now = esp_timer_get_time();
    int level = gpio_get_level(GPIO_NUM_0);
    if (candidate != level) { candidate = level; changed_at = now; }
    if (stable == candidate || now - changed_at < 40000) return;
    stable = candidate;
    if (stable) {
        if (pending) {
            if (tft_demo_next_page()) ESP_LOGI(TAG, "BOOT released, next TFT page");
            else {
                esp_err_t err = rgb_control_next(true);
                ESP_LOGI(TAG, "BOOT released, next color: %s", esp_err_to_name(err));
            }
            pending = false;
        }
        seen_idle = true;
    } else if (seen_idle) {
        pending = true;
    }
}

static void update_tft_status(void)
{
    static int64_t next_update;
    int64_t now = esp_timer_get_time();
    if (now < next_update) return;
    next_update = now + 250000;
    tft_ui_status_t status = {0};
    portENTER_CRITICAL(&s_network_lock);
    status.wifi_connected = s_wifi_connected;
    memcpy(status.ip, s_ip, sizeof(status.ip));
    portEXIT_CRITICAL(&s_network_lock);
    wifi_ap_record_t ap;
    if (status.wifi_connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) status.rssi = ap.rssi;
    rgb_state_t led;
    rgb_control_get(&led);
    status.led_on = led.on;
    status.red = led.r;
    status.green = led.g;
    status.blue = led.b;
    status.brightness = led.brightness;
    tft_demo_update(&status);
    xiaozhi_chat_wifi(status.wifi_connected);
}

void app_main(void)
{
    crash_diagnostics_init();
    if (mail_bridge_init() != ESP_OK) ESP_LOGW(TAG, "Mail bridge unavailable");
    ESP_LOGI(TAG, "ESP32-S3 N16R8: ST7735S TFT + Wi-Fi RGB web control (WS2812 GPIO48, BOOT GPIO0)");
    esp_err_t display_err = tft_demo_start();
    if (display_err != ESP_OK) ESP_LOGE(TAG, "TFT task start failed: %s", esp_err_to_name(display_err));
    if (rgb_control_init() != ESP_OK) {
        ESP_LOGE(TAG, "RGB driver init failed; check RMT configuration");
        return;
    }
    gpio_config_t boot = {.pin_bit_mask = 1ULL << GPIO_NUM_0, .mode = GPIO_MODE_INPUT,
                          .pull_up_en = GPIO_PULLUP_ENABLE};
    ESP_ERROR_CHECK(gpio_config(&boot));
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        err = nvs_flash_erase();
        if (err == ESP_OK) err = nvs_flash_init();
    }
    if (err == ESP_OK) {
        esp_err_t chat_err = xiaozhi_chat_start();
        if (chat_err != ESP_OK) ESP_LOGE(TAG, "Chat service start failed: %s", esp_err_to_name(chat_err));
        esp_err_t mic_err = voice_input_init();
        if (mic_err != ESP_OK) ESP_LOGE(TAG, "Microphone initialization failed: %s", esp_err_to_name(mic_err));
        esp_err_t wake_err = wake_voice_init();
        if (wake_err != ESP_OK) ESP_LOGE(TAG, "Wake mode initialization failed: %s", esp_err_to_name(wake_err));
        esp_err_t speaker_err = speaker_output_init();
        if (speaker_err != ESP_OK) ESP_LOGE(TAG, "Speaker initialization failed: %s", esp_err_to_name(speaker_err));
        esp_err_t camera_err = camera_preview_init();
        if (camera_err != ESP_OK) ESP_LOGE(TAG, "Camera service initialization failed: %s", esp_err_to_name(camera_err));
        esp_err_t board_err = baseboard_io_start();
        if (board_err != ESP_OK) ESP_LOGE(TAG, "Baseboard initialization failed: %s", esp_err_to_name(board_err));
        if (start_wifi()) start_webserver();
    } else {
        ESP_LOGE(TAG, "NVS init failed: %s; BOOT control remains available", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "Initial RGB is OFF; press and release BOOT or use the web page to select a color.");
    for (;;) {
        rgb_control_poll();
        mail_bridge_poll();
        poll_wifi();
        poll_boot();
        update_tft_status();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

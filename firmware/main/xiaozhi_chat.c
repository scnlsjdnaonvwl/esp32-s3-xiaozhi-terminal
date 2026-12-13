#include "xiaozhi_chat.h"
#include "chat_text.h"
#include "tft_demo.h"
#include "local_speech.h"
#include "voice_input.h"
#include "voice_upload_guard.h"
#include "dialog_guard.h"
#include "baseboard_io.h"
#include "speaker_output.h"
#include "camera_preview.h"
#include "audio_wire.h"
#include "device_mcp.h"
#include "camera_vision.h"
#include "wake_voice.h"
#include "app_version.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include <stdatomic.h>
#include "cJSON.h"
#include "sdkconfig.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_crt_bundle.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "crash_diagnostics.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif_sntp.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_websocket_client.h"
#include "esp_opus_enc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#define JSON_LIMIT 16384
#define QUESTION_LIMIT 1024
#define REPLY_LIMIT 6144
#define APP_VERSION APP_FIRMWARE_VERSION
static const char *TAG = "XIAOZHI";
static SemaphoreHandle_t s_lock;
static QueueHandle_t s_queue;
typedef struct {
    bool wifi, bound, connected, busy, truncated, voice, recording;
    bool voice_connecting, voice_uploading, voice_auto;
    unsigned server_endpoints, local_endpoints;
    char endpoint_source[32];
    unsigned revision, turn, audio_frames, audio_stack_free, upload_failures, last_send_ms;
    unsigned recoveries, reply_timeouts, reply_stalls, playback_stalls, manual_cancels;
    unsigned wait_ms, worker_gap_ms, queue_depth;
    unsigned tx_pending, tx_dropped, tx_lock_retries, tx_lock_ms, tx_write_ms;
    int tx_result, tx_returned, tx_errno, tx_tls, codec_result;
    int transport_type, transport_errno, transport_tls;
    char upload_stage[24];
    bool transport_closing;
    char dialog_stage[24], last_recovery[192];
    char last_upload_error[192];
    char phase[24], hint[256], code[24], mac[18], uuid[37], last_event[64];
    char question[QUESTION_LIMIT + 1], answer[REPLY_LIMIT];
    char recognized_question[QUESTION_LIMIT + 1];
} chat_state_t;
static chat_state_t s_state;
typedef enum {JOB_SEND, JOB_VOICE, JOB_STREAM_START, JOB_STREAM_PROGRESS,
              JOB_DEMO, JOB_WAKE_INIT, JOB_WAKE, JOB_FOLLOWUP,
              WS_UP, WS_DOWN, WS_JSON, WS_AUDIO, WS_OVERFLOW} job_type_t;
typedef struct {job_type_t type; unsigned generation; char *text; int16_t *pcm; size_t samples; uint8_t *audio; size_t audio_size;} job_t;
static esp_websocket_client_handle_t s_ws;
static esp_websocket_client_handle_t s_retired_ws;
static bool s_open_requested;
static atomic_uint s_generation, s_input_epoch;
enum { CONTROL_CANCEL = 1, CONTROL_RESET = 2, CONTROL_RETRY = 4 };
static atomic_uint s_control;
static atomic_bool s_cleanup;
static char s_url[768], s_token[1536], s_session[160];
static int s_protocol = 1;
/* Callback-only fragment assembly. Its storage outlives the WebSocket task. */
static char *s_rx;
static size_t s_rx_len;
static bool s_rx_text, s_rx_binary, s_rx_bad;
static atomic_bool s_event_overflow;
static atomic_bool s_wake_pending;
static atomic_bool s_stream_progress_queued;
static atomic_bool s_interrupt_requested;
static atomic_bool s_mail_photo_started;
static bool s_hello, s_pending;
static bool s_tts_done, s_audio_error, s_audio_seen, s_audio_supported = true;
static bool s_voice_stream_active, s_voice_stream_pending, s_suppress_tts_until_stt;
static voice_upload_guard_t s_upload_guard;
/* Owned exclusively by chat_task; telemetry is copied under s_lock. */
static dialog_guard_t s_dialog;
static void *s_voice_encoder;
static uint8_t *s_voice_encoded;
static int s_voice_output_bytes;
static unsigned s_server_rate = 24000, s_server_frame_ms = 60;
static int64_t s_deadline;
/* Only the chat worker owns a submitted recording, including while reconnecting. */
static int16_t *s_pending_pcm;
static size_t s_pending_samples;

static void dispose_voice_encoder(void)
{
    if (s_voice_encoder) esp_opus_enc_close(s_voice_encoder);
    s_voice_encoder = NULL;
    free(s_voice_encoded); s_voice_encoded = NULL;
    s_voice_output_bytes = 0;
}

static void stream_reset(void)
{
    s_voice_stream_active = false;
    s_voice_stream_pending = false;
    memset(&s_upload_guard, 0, sizeof(s_upload_guard));
    /* Match upstream's persistent Opus encoder. A new utterance resets it;
     * do not allocate/free its working memory on every follow-up. */
    if (s_ws) esp_websocket_client_clear_audio_queue(s_ws);
    atomic_store(&s_stream_progress_queued, false);
    voice_input_stream_release();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.voice_connecting=s_state.voice_uploading=false;
    xSemaphoreGive(s_lock);
}

static void *external_alloc(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(size);
}

static char *external_copy(const char *text)
{
    size_t n = strlen(text) + 1;
    char *copy = external_alloc(n);
    if (copy) memcpy(copy, text, n);
    return copy;
}

static const char *string_field(cJSON *object, const char *name)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    return cJSON_IsString(item) ? item->valuestring : "";
}

static void phase(const char *name, const char *hint)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    chat_text_copy(s_state.phase, sizeof(s_state.phase), name);
    chat_text_copy(s_state.hint, sizeof(s_state.hint), hint);
    ++s_state.revision;
    xSemaphoreGive(s_lock);
}

static bool wifi_up(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool connected = s_state.wifi;
    xSemaphoreGive(s_lock);
    return connected;
}

static void failure(const char *hint)
{
    atomic_store(&s_cleanup, true);
    if (s_voice_stream_active || s_voice_stream_pending || s_voice_encoder || s_upload_guard.requested) stream_reset();
    atomic_store(&s_interrupt_requested, false);
    s_suppress_tts_until_stt = false;
    voice_input_cancel();
    wake_voice_end_conversation();
    speaker_output_cancel();
    s_tts_done = false;
    s_dialog = (dialog_guard_t){0};
    free(s_pending_pcm); s_pending_pcm = NULL; s_pending_samples = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.busy = false;
    s_state.recording = false;
    xSemaphoreGive(s_lock);
    s_pending = false;
    phase("error", hint);
    tft_demo_show_text("连接提示", hint);
    ESP_LOGW(TAG, "%s", hint);
    atomic_store(&s_cleanup, false);
}

static esp_err_t identity_init(void)
{
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));
    snprintf(s_state.mac, sizeof(s_state.mac), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    nvs_handle_t handle;
    esp_err_t err = nvs_open("board", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    size_t size = sizeof(s_state.uuid);
    err = nvs_get_str(handle, "uuid", s_state.uuid, &size);
    if (err == ESP_ERR_NVS_NOT_FOUND || (err == ESP_OK && strlen(s_state.uuid) != 36)) {
        uint8_t bytes[16];
        esp_fill_random(bytes, sizeof(bytes));
        bytes[6] = (bytes[6] & 15) | 0x40;
        bytes[8] = (bytes[8] & 63) | 0x80;
        snprintf(s_state.uuid, sizeof(s_state.uuid),
            "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
            bytes[0],bytes[1],bytes[2],bytes[3],bytes[4],bytes[5],bytes[6],bytes[7],
            bytes[8],bytes[9],bytes[10],bytes[11],bytes[12],bytes[13],bytes[14],bytes[15]);
        err = nvs_set_str(handle, "uuid", s_state.uuid);
        if (err == ESP_OK) err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static char *device_json(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    uint32_t flash_size = 0;
    esp_flash_get_size(NULL, &flash_size);
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    const esp_app_desc_t *app = esp_app_get_description();
    cJSON_AddNumberToObject(root, "version", 2);
    cJSON_AddStringToObject(root, "language", "zh-CN");
    cJSON_AddNumberToObject(root, "flash_size", flash_size);
    cJSON_AddNumberToObject(root, "psram_size", heap_caps_get_total_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(root, "minimum_free_heap_size", esp_get_minimum_free_heap_size());
    cJSON_AddStringToObject(root, "mac_address", s_state.mac);
    cJSON_AddStringToObject(root, "uuid", s_state.uuid);
    cJSON_AddStringToObject(root, "chip_model_name", "esp32s3");
    cJSON *info = cJSON_AddObjectToObject(root, "chip_info");
    cJSON_AddNumberToObject(info, "model", chip.model);
    cJSON_AddNumberToObject(info, "cores", chip.cores);
    cJSON_AddNumberToObject(info, "revision", chip.revision);
    cJSON_AddNumberToObject(info, "features", chip.features);
    cJSON *application = cJSON_AddObjectToObject(root, "application");
    cJSON_AddStringToObject(application, "name", app->project_name);
    cJSON_AddStringToObject(application, "version", APP_VERSION);
    cJSON_AddStringToObject(application, "idf_version", app->idf_ver);
    char compiled[64], sha[65];
    snprintf(compiled, sizeof(compiled), "%sT%sZ", app->date, app->time);
    for (int i = 0; i < 32; ++i) snprintf(sha + 2*i, 3, "%02x", app->app_elf_sha256[i]);
    cJSON_AddStringToObject(application, "compile_time", compiled);
    cJSON_AddStringToObject(application, "elf_sha256", sha);
    cJSON *partitions = cJSON_AddArrayToObject(root, "partition_table");
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, NULL);
    while (it) {
        const esp_partition_t *p = esp_partition_get(it);
        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "label", p->label);
        cJSON_AddNumberToObject(entry, "type", p->type);
        cJSON_AddNumberToObject(entry, "subtype", p->subtype);
        cJSON_AddNumberToObject(entry, "address", p->address);
        cJSON_AddNumberToObject(entry, "size", p->size);
        cJSON_AddItemToArray(partitions, entry);
        it = esp_partition_next(it);
    }
    cJSON *ota = cJSON_AddObjectToObject(root, "ota");
    cJSON_AddStringToObject(ota, "label", "factory");
    cJSON *display = cJSON_AddObjectToObject(root, "display");
    cJSON_AddBoolToObject(display, "monochrome", false);
    cJSON_AddNumberToObject(display, "width", TFT_WIDTH);
    cJSON_AddNumberToObject(display, "height", TFT_HEIGHT);
    cJSON *board = cJSON_AddObjectToObject(root, "board");
    cJSON_AddStringToObject(board, "type", "bread-compact-wifi");
    cJSON_AddStringToObject(board, "name", "esp32s3-st7735-text");
    cJSON_AddStringToObject(board, "mac", s_state.mac);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

typedef struct {char *data; size_t used; bool overflow;} http_buffer_t;
static esp_err_t http_event(esp_http_client_event_t *event)
{
    http_buffer_t *buffer = event->user_data;
    if (event->event_id == HTTP_EVENT_ON_DATA && event->data_len > 0) {
        if (buffer->used + event->data_len >= JSON_LIMIT) {
            buffer->overflow = true;
            return ESP_FAIL;
        }
        memcpy(buffer->data + buffer->used, event->data, event->data_len);
        buffer->used += event->data_len;
        buffer->data[buffer->used] = 0;
    }
    return ESP_OK;
}

static char *post_json(const char *url, const char *body, int *status)
{
    *status = 0;
    http_buffer_t response = {.data = external_alloc(JSON_LIMIT)};
    if (!response.data) return NULL;
    response.data[0] = 0;
    esp_http_client_config_t config = {
        .url = url, .method = HTTP_METHOD_POST, .timeout_ms = 15000,
        .crt_bundle_attach = esp_crt_bundle_attach, .disable_auto_redirect = true,
        .event_handler = http_event, .user_data = &response, .buffer_size = 2048,
    };
    esp_http_client_handle_t http = esp_http_client_init(&config);
    if (!http) { free(response.data); return NULL; }
    esp_http_client_set_header(http, "Activation-Version", "1");
    esp_http_client_set_header(http, "Device-Id", s_state.mac);
    esp_http_client_set_header(http, "Client-Id", s_state.uuid);
    esp_http_client_set_header(http, "User-Agent", "bread-compact-wifi/2.3.0-speaker.1");
    esp_http_client_set_header(http, "Accept-Language", "zh-CN");
    esp_http_client_set_header(http, "Content-Type", "application/json");
    esp_http_client_set_post_field(http, body, strlen(body));
    esp_err_t err = esp_http_client_perform(http);
    *status = esp_http_client_get_status_code(http);
    esp_http_client_cleanup(http);
    if (err != ESP_OK || response.overflow) {
        ESP_LOGW(TAG, "Device configuration request failed: %s, status=%d", esp_err_to_name(err), *status);
        free(response.data);
        return NULL;
    }
    return response.data;
}

/* 1 = bound, 0 = waiting for activation, -1 = network/server error. */
static int check_device(void)
{
    phase("checking", "正在向小智官网查询设备状态……");
    char *body = device_json();
    if (!body) return -1;
    int status;
    char *response = post_json(CONFIG_APP_XIAOZHI_OTA_URL, body, &status);
    free(body);
    if (!response || status != 200) {
        free(response);
        failure("小智设备服务暂时无法访问，请检查联网后点“重连”。");
        return -1;
    }
    cJSON *root = cJSON_Parse(response);
    free(response);
    if (!root) { failure("小智设备配置返回格式异常。"); return -1; }
    cJSON *server_time = cJSON_GetObjectItemCaseSensitive(root, "server_time");
    cJSON *timestamp = cJSON_GetObjectItemCaseSensitive(server_time, "timestamp");
    if (cJSON_IsNumber(timestamp) && timestamp->valuedouble > 1700000000000.0) {
        int64_t milliseconds = (int64_t)timestamp->valuedouble;
        struct timeval tv = {.tv_sec = milliseconds / 1000, .tv_usec = (milliseconds % 1000) * 1000};
        settimeofday(&tv, NULL);
    }
    cJSON *activation = cJSON_GetObjectItemCaseSensitive(root, "activation");
    const char *code = string_field(activation, "code");
    const char *challenge = string_field(activation, "challenge");
    if (*code || *challenge) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool changed = strcmp(s_state.code, code) != 0;
        chat_text_copy(s_state.code, sizeof(s_state.code), code);
        s_state.bound = false;
        xSemaphoreGive(s_lock);
        phase("activation", "请在小智官网控制台添加设备，输入下方激活码。绑定后这里会自动继续。");
        char screen[384];
        snprintf(screen, sizeof(screen), "激活码：\n%s\n\n登录 xiaozhi.me\n添加设备并输入激活码。\n绑定后会自动连接。", code);
        tft_demo_show_text("小智设备绑定", screen);
        if (changed) ESP_LOGI(TAG, "ACTIVATION CODE: %s | Add device at https://xiaozhi.me", code);
        bool has_challenge = *challenge != 0;
        cJSON_Delete(root);
        if (has_challenge) {
            char url[896];
            snprintf(url, sizeof(url), "%s%sactivate", CONFIG_APP_XIAOZHI_OTA_URL,
                     CONFIG_APP_XIAOZHI_OTA_URL[strlen(CONFIG_APP_XIAOZHI_OTA_URL)-1] == '/' ? "" : "/");
            /* DIY boards have no provisioned HMAC key: official payload is {}. */
            response = post_json(url, "{}", &status);
            free(response);
            if (status == 200) ESP_LOGI(TAG, "Device activation accepted; refreshing configuration");
        }
        return 0;
    }
    cJSON *ws = cJSON_GetObjectItemCaseSensitive(root, "websocket");
    const char *url = string_field(ws, "url"), *token = string_field(ws, "token");
    cJSON *version = cJSON_GetObjectItemCaseSensitive(ws, "version");
    if (strncmp(url, "wss://", 6) || strlen(url) >= sizeof(s_url) || strlen(token) >= sizeof(s_token)) {
        cJSON_Delete(root);
        failure("官网尚未返回可用的加密 WebSocket 配置。请确认设备已绑定后重连。");
        return -1;
    }
    strcpy(s_url, url);
    strcpy(s_token, token);
    s_protocol = cJSON_IsNumber(version) ? version->valueint : 1;
    if (s_protocol < 1 || s_protocol > 3) s_protocol = 1;
    cJSON_Delete(root);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.bound = true;
    s_state.code[0] = 0;
    xSemaphoreGive(s_lock);
    phase("connecting", "设备已绑定，正在连接小智……");
    ESP_LOGI(TAG, "Device configuration ready (WebSocket protocol %d); service credentials kept private", s_protocol);
    return 1;
}

static void queue_ws(job_type_t type, unsigned generation, char *text)
{
    job_t job = {.type = type, .generation = generation, .text = text};
    if (xQueueSend(s_queue, &job, pdMS_TO_TICKS(100)) != pdTRUE) {
        free(text);
        atomic_store(&s_event_overflow, true);
        ESP_LOGW(TAG, "WebSocket event queue full");
    }
}

static void ws_event(void *argument, esp_event_base_t base, int32_t id, void *data)
{
    (void)base;
    unsigned generation = (unsigned)(uintptr_t)argument;
    if (generation != atomic_load(&s_generation)) return;
    if (id == WEBSOCKET_EVENT_ERROR && data) {
        esp_websocket_event_data_t *event = data;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_state.transport_type = event->error_handle.error_type;
        s_state.transport_errno = event->error_handle.esp_transport_sock_errno;
        s_state.transport_tls = event->error_handle.esp_tls_stack_err;
        xSemaphoreGive(s_lock);
    } else if (id == WEBSOCKET_EVENT_CONNECTED) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_state.transport_type = s_state.transport_errno = s_state.transport_tls = 0;
        xSemaphoreGive(s_lock);
        s_rx_len = 0; s_rx_text = s_rx_binary = false; s_rx_bad = false;
        queue_ws(WS_UP, generation, NULL);
    } else if (id == WEBSOCKET_EVENT_DISCONNECTED || id == WEBSOCKET_EVENT_CLOSED) {
        queue_ws(WS_DOWN, generation, NULL);
    } else if (id == WEBSOCKET_EVENT_DATA) {
        esp_websocket_event_data_t *event = data;
        if (event->op_code == 1 && event->payload_offset == 0) {
            s_rx_len = 0; s_rx_text = true; s_rx_binary = false; s_rx_bad = false;
        } else if (event->op_code == 2 && event->payload_offset == 0) {
            s_rx_len = 0; s_rx_text = false; s_rx_binary = true; s_rx_bad = false;
        }
        if ((!s_rx_text && !s_rx_binary) ||
            (event->op_code != 0 && event->op_code != 1 && event->op_code != 2)) return;
        if (event->data_len > 0 && !s_rx_bad) {
            if (s_rx_len + event->data_len >= JSON_LIMIT) s_rx_bad = true;
            else {
                memcpy(s_rx + s_rx_len, event->data_ptr, event->data_len);
                s_rx_len += event->data_len;
            }
        }
        if (event->fin && event->payload_offset + event->data_len >= event->payload_len) {
            if (s_rx_bad) queue_ws(WS_OVERFLOW, generation, NULL);
            else if (s_rx_text) {
                s_rx[s_rx_len] = 0;
                queue_ws(WS_JSON, generation, external_copy(s_rx));
            } else {
                uint8_t *copy = external_alloc(s_rx_len);
                if (!copy) atomic_store(&s_event_overflow, true);
                else {
                    memcpy(copy, s_rx, s_rx_len);
                    job_t job = {.type = WS_AUDIO, .generation = generation,
                        .audio = copy, .audio_size = s_rx_len};
                    /* JSON and binary packets share one FIFO to preserve
                     * hello/start/audio/stop order even on a bursty network. */
                    if (xQueueSend(s_queue, &job, pdMS_TO_TICKS(100)) != pdTRUE) {
                        free(copy); atomic_store(&s_event_overflow, true);
                    }
                }
            }
            s_rx_text = s_rx_binary = false;
        }
    }
}

static bool ws_send(cJSON *root)
{
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return false;
    size_t length = strlen(json);
    /* Control messages can briefly wait behind the SDK's PING/PONG write.
     * Audio never uses this synchronous path during live capture. */
    int timeout_ms = 5000;
    int sent = s_ws ? esp_websocket_client_send_text(s_ws, json, length, pdMS_TO_TICKS(timeout_ms)) : -1;
    free(json);
    return sent == (int)length;
}

static void close_ws(void)
{
    if (s_voice_stream_active || s_voice_stream_pending) stream_reset();
    atomic_store(&s_interrupt_requested, false);
    s_suppress_tts_until_stt = false;
    s_open_requested = false;
    if (s_ws) {
        /* One retired client at most. Do not block this event loop on network
         * shutdown, and never free a handle while its SDK task can use it. */
        ++s_generation;
        s_retired_ws = s_ws;
        s_ws = NULL;
        esp_websocket_client_request_stop(s_retired_ws);
    }
    s_hello = false;
    atomic_store(&s_mail_photo_started, false);
    device_mcp_reset_session();
    s_session[0] = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.connected = false;
    xSemaphoreGive(s_lock);
}

static void reap_ws(void)
{
    if (s_retired_ws && esp_websocket_client_is_stopped(s_retired_ws)) {
        esp_websocket_client_destroy(s_retired_ws);
        s_retired_ws = NULL;
    }
}

static bool start_ws_transport(void)
{
    reap_ws();
    /* Reuse the receive assembler only after the old task has exited. A new
     * request can capture PCM meanwhile; the 15-second connect guard applies. */
    if (s_retired_ws) return true;
    char headers[1900];
    int n = snprintf(headers, sizeof(headers),
        "Protocol-Version: %d\r\nDevice-Id: %s\r\nClient-Id: %s\r\n%s%s%s\r\n",
        s_protocol, s_state.mac, s_state.uuid,
        *s_token ? "Authorization: " : "",
        *s_token && !strchr(s_token, ' ') ? "Bearer " : "", s_token);
    if (n < 0 || n >= sizeof(headers)) { s_open_requested = false; return false; }
    esp_websocket_client_config_t config = {
        .uri = s_url, .headers = headers, .disable_auto_reconnect = true,
        .crt_bundle_attach = esp_crt_bundle_attach, .network_timeout_ms = 4000,
        .task_stack = 8192, .buffer_size = 2048, .ping_interval_sec = 20,
        .user_agent = "xiaozhi-esp32-speaker/2.3.0", .task_name = "xz_websocket",
    };
    ++s_generation;
    s_ws = esp_websocket_client_init(&config);
    if (!s_ws) { s_open_requested = false; return false; }
    if (esp_websocket_client_enable_audio_queue(s_ws) != ESP_OK) { close_ws(); return false; }
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event, (void *)(uintptr_t)s_generation);
    esp_err_t err = esp_websocket_client_start(s_ws);
    if (err != ESP_OK) { close_ws(); return false; }
    s_open_requested = false;
    return true;
}

static bool open_ws(void)
{
    close_ws();
    s_open_requested = true;
    s_deadline = esp_timer_get_time() + 20000000;
    phase("connecting", "正在连接小智，请稍候……");
    return start_ws_transport();
}

static void send_hello(void)
{
    cJSON *hello = cJSON_CreateObject();
    cJSON_AddStringToObject(hello, "type", "hello");
    cJSON_AddNumberToObject(hello, "version", s_protocol);
    cJSON_AddStringToObject(hello, "transport", "websocket");
    cJSON *features = cJSON_AddObjectToObject(hello, "features");
    cJSON_AddBoolToObject(features, "mcp", true);
    cJSON *audio = cJSON_AddObjectToObject(hello, "audio_params");
    cJSON_AddStringToObject(audio, "format", "opus");
    cJSON_AddNumberToObject(audio, "sample_rate", 16000);
    cJSON_AddNumberToObject(audio, "channels", 1);
    cJSON_AddNumberToObject(audio, "frame_duration", 60);
    if (!ws_send(hello)) failure("小智握手消息发送失败，请重连。");
}

static esp_err_t send_audio_packet(const uint8_t *data,size_t length,void *context)
{
    (void)context;
    if (atomic_load(&s_control)) return ESP_FAIL;
    if (!length) return ESP_ERR_INVALID_SIZE;
    uint8_t packet[1536];
    size_t header=0;
    static uint32_t timestamp;
    if (s_protocol==2) {
        /* Official BinaryProtocol2: network byte order, 16-byte header. */
        memset(packet,0,16);packet[1]=2;
        timestamp+=60;
        packet[8]=timestamp>>24;packet[9]=timestamp>>16;packet[10]=timestamp>>8;packet[11]=timestamp;
        packet[12]=length>>24;packet[13]=length>>16;packet[14]=length>>8;packet[15]=length;
        header=16;
    } else if (s_protocol==3) {
        memset(packet,0,4);packet[2]=length>>8;packet[3]=length;header=4;
    }
    if (length+header>sizeof(packet)) return ESP_ERR_INVALID_SIZE;
    memcpy(packet+header,data,length);
    if (s_voice_stream_active || s_voice_stream_pending) {
        /* Copy only into a bounded PSRAM queue. The existing WebSocket task
         * owns socket writes; PCM capture and Opus never wait for TCP here. */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_state.audio_stack_free = uxTaskGetStackHighWaterMark(NULL);
        xSemaphoreGive(s_lock);
        return s_ws ? esp_websocket_client_queue_audio(s_ws, packet, length+header) : ESP_ERR_INVALID_STATE;
    }
    int64_t started = esp_timer_get_time();
    bool sent = s_ws && esp_websocket_client_send_bin(s_ws,(char *)packet,length+header,
        pdMS_TO_TICKS(5000))==(int)(length+header);
    xSemaphoreTake(s_lock,portMAX_DELAY);
    if (sent) ++s_state.audio_frames;
    s_state.last_send_ms=(unsigned)((esp_timer_get_time()-started)/1000);
    s_state.audio_stack_free=uxTaskGetStackHighWaterMark(NULL);
    xSemaphoreGive(s_lock);
    return sent ? ESP_OK:ESP_FAIL;
}

static bool listen_state(const char *state)
{
    cJSON *root=cJSON_CreateObject();
    cJSON_AddStringToObject(root,"session_id",s_session);
    cJSON_AddStringToObject(root,"type","listen");
    cJSON_AddStringToObject(root,"state",state);
    if (!strcmp(state,"start")) {
        /* Upstream kListeningModeAutoStop -> "auto". Text synthesis and PTT
         * remain manual; only a live automatic capture uses cloud endpointing. */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool automatic = s_voice_stream_pending && s_state.voice_auto;
        xSemaphoreGive(s_lock);
        cJSON_AddStringToObject(root,"mode",automatic ? "auto" : "manual");
    }
    return ws_send(root);
}

static bool abort_speaking(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return false;
    cJSON_AddStringToObject(root, "session_id", s_session);
    cJSON_AddStringToObject(root, "type", "abort");
    return ws_send(root);
}

static void upload_failure(const char *hint)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ++s_state.upload_failures;
    chat_text_copy(s_state.last_upload_error, sizeof(s_state.last_upload_error), hint);
    xSemaphoreGive(s_lock);
    /* Clear busy/recording before closing a slow transport, so the webpage
       does not remain on "uploading" while network teardown is finishing. */
    failure(hint);
    close_ws();
}

static ws_audio_stats_t sync_audio_progress(void)
{
    ws_audio_stats_t stats = {0};
    if (!esp_websocket_client_audio_stats(s_ws, &stats)) return stats;
    if (stats.last_sent_us > s_upload_guard.last_sent_us)
        voice_upload_guard_sent(&s_upload_guard, stats.last_sent_us);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.audio_frames = stats.sent;
    s_state.tx_pending = stats.pending;
    s_state.tx_dropped = stats.dropped;
    s_state.tx_lock_retries = stats.lock_retries;
    s_state.tx_lock_ms = stats.last.lock_ms; s_state.tx_write_ms = stats.last.write_ms;
    s_state.tx_result = stats.last.result; s_state.tx_returned = stats.last.returned;
    s_state.tx_errno = stats.last.socket_errno; s_state.tx_tls = stats.last.tls_error;
    s_state.last_send_ms = stats.last.lock_ms + stats.last.write_ms;
    xSemaphoreGive(s_lock);
    return stats;
}

static void audio_transport_failure(ws_audio_stats_t stats)
{
    char hint[192];
    const char *where = stats.last.result == WS_TX_LOCK_BUSY ? "tx_lock"
        : stats.last.result == WS_TX_NO_MEMORY ? "tx_buffer"
        : stats.last.result == WS_TX_NOT_CONNECTED ? "disconnected" : "socket_write";
    xSemaphoreTake(s_lock, portMAX_DELAY);
    chat_text_copy(s_state.upload_stage, sizeof(s_state.upload_stage), where);
    xSemaphoreGive(s_lock);
    snprintf(hint, sizeof(hint), "音频发送失败[%s]，返回%d，errno=%d，TLS=%d；已发送%u帧。请查看网页发送诊断。",
        where, stats.last.returned, stats.last.socket_errno, stats.last.tls_error, stats.sent);
    upload_failure(hint);
}

static void start_voice_stream(void)
{
    if (!s_voice_stream_pending && !s_voice_stream_active) {
        /* Every turn owns fresh reply state, including a turn following an
         * interrupted/empty/error reply. Never inherit tts_done or accepting. */
        s_tts_done = s_audio_error = s_audio_seen = false;
        s_suppress_tts_until_stt = false;
        s_pending = false;
        speaker_output_cancel();
        dialog_guard_input(&s_dialog, esp_timer_get_time());
    }
    if (!s_upload_guard.requested) voice_upload_guard_start(&s_upload_guard, esp_timer_get_time());
    if (!s_hello || !s_ws || !esp_websocket_client_is_connected(s_ws)) {
        /* Reconnect now, while I2S keeps filling the bounded PCM buffer. Do
           not wait for the question to finish and replay it in real time. */
        if (((!s_ws && !s_open_requested) || s_hello) && !open_ws()) {
            upload_failure("录音开始时重连小智失败，请检查网络后重试。"); return;
        }
        s_voice_stream_pending=true;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_state.voice_connecting=true; s_state.voice_uploading=false;
        xSemaphoreGive(s_lock);
        phase("recording", "正在重连小智，语音暂存于 RAM；连接就绪后立即上传。");
        tft_demo_show_text("正在连接语音", "正在重连小智。\n\n你可以继续说话，语音暂存于 RAM。\n连接就绪后会直接上传。\n不写入 Flash 或文件。");
        return;
    }
    s_voice_stream_pending=true; /* Bounds listen/start and codec setup failures too. */
    esp_websocket_client_clear_audio_queue(s_ws);
    if (atomic_exchange(&s_interrupt_requested, false)) {
        speaker_output_cancel();
        s_tts_done = false;
        s_suppress_tts_until_stt = true;
        if (!abort_speaking()) {
            upload_failure("打断上一次回答失败，请重连后重试。"); return;
        }
    }
    esp_opus_enc_config_t config = ESP_OPUS_ENC_CONFIG_DEFAULT();
    config.sample_rate = VOICE_RATE; config.channel = 1; config.bitrate = 24000;
    config.frame_duration = ESP_OPUS_ENC_FRAME_DURATION_60_MS;
    config.complexity = 0; config.enable_vbr = true;
    int input_bytes = 0;
    int codec_result = s_voice_encoder ? esp_opus_enc_reset(s_voice_encoder)
        : esp_opus_enc_open(&config, sizeof(config), &s_voice_encoder);
    if (codec_result != ESP_AUDIO_ERR_OK ||
        (codec_result = esp_opus_enc_get_frame_size(s_voice_encoder, &input_bytes, &s_voice_output_bytes)) != ESP_AUDIO_ERR_OK ||
        input_bytes != 960 * sizeof(int16_t) || s_voice_output_bytes <= 0 ||
        (!s_voice_encoded && !(s_voice_encoded = external_alloc(s_voice_output_bytes)))) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_state.codec_result = codec_result;
        chat_text_copy(s_state.upload_stage, sizeof(s_state.upload_stage), "codec_init");
        xSemaphoreGive(s_lock);
        dispose_voice_encoder();
        upload_failure("Opus编码器初始化失败[codec_init]，请查看网页编码错误码和内存。"); return;
    }
    if (!listen_state("start")) {
        upload_failure("实时语音通道启动失败，请重连。"); return;
    }
    /* Catch-up time starts when listen/start is actually written, including
     * any earlier wait behind transport control traffic. */
    voice_upload_guard_connected(&s_upload_guard, esp_timer_get_time());
    s_voice_stream_pending=false;
    s_voice_stream_active = true;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.voice_connecting=false; s_state.voice_uploading=true;
    xSemaphoreGive(s_lock);
    phase("recording", "麦克风正在实时上传；松开 PTT1 或静音结束后小智即可处理。");
    tft_demo_show_text("语音正在上传", "麦克风连接已就绪。\n\n语音边录边传。\n语音模式由云端自动断句；\n本地静音两秒兜底。\nPTT1 松开按键结束，最长20秒。");
    xiaozhi_chat_stream_progress();
}

static void progress_voice_stream(void)
{
    atomic_store(&s_stream_progress_queued, false);
    if (atomic_load(&s_control)) return;
    if (!s_voice_stream_active && !s_voice_stream_pending) return;
    voice_stream_status_t status;
    voice_input_stream_status(&status);
    ws_audio_stats_t tx = sync_audio_progress();
    if (tx.failed) { audio_transport_failure(tx); return; }
    voice_upload_health_t health=voice_upload_guard_check(&s_upload_guard, esp_timer_get_time(),
        (status.captured>=status.consumed ? status.captured-status.consumed : 0) + tx.pending * 960,
        status.recording);
    if (health != VOICE_UPLOAD_HEALTHY) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        chat_text_copy(s_state.upload_stage, sizeof(s_state.upload_stage),
            health == VOICE_UPLOAD_CONNECT_TIMEOUT ? "connect_timeout"
            : health == VOICE_UPLOAD_STALLED ? "tx_progress"
            : health == VOICE_UPLOAD_BACKLOG ? "pcm_backlog" : "upload_total");
        xSemaphoreGive(s_lock);
        upload_failure(health==VOICE_UPLOAD_CONNECT_TIMEOUT ? "小智重连超过15秒，已结束本次录音；请检查网络后重新提问。"
            : health==VOICE_UPLOAD_STALLED ? "音频发送连续8秒没有进展，已释放本轮；请查看网页的锁等待和写入诊断。"
            : health==VOICE_UPLOAD_BACKLOG ? "语音上传积压超过3秒，已结束本次录音；请检查网络后重新提问。"
            : "本轮录音和上传超过30秒，已自动结束，避免一直停在上传状态。");
        return;
    }
    if (!s_voice_stream_active) {
        if (status.cancelled) {
            stream_reset();
            xiaozhi_chat_cancel_voice("录音已取消，重连等待已结束。");
        }
        return;
    }
    int64_t batch_started=esp_timer_get_time();
    int16_t frame[960];
    for (unsigned processed = 0; processed < 8; ++processed) {
        bool done = false, cancelled = false;
        size_t samples = voice_input_stream_read(frame, 960, &done, &cancelled);
        if (cancelled) {
            if (!abort_speaking()) close_ws();
            stream_reset();
            xiaozhi_chat_cancel_voice("录音已取消，实时语音已停止。");
            return;
        }
        if (samples) {
            esp_audio_enc_in_frame_t in = {.buffer = (uint8_t *)frame, .len = sizeof(frame)};
            esp_audio_enc_out_frame_t out = {.buffer = s_voice_encoded, .len = s_voice_output_bytes};
            int encoded = esp_opus_enc_process(s_voice_encoder, &in, &out);
            if (encoded != ESP_AUDIO_ERR_OK || out.encoded_bytes <= 0 || out.encoded_bytes > s_voice_output_bytes) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_state.codec_result = encoded;
                chat_text_copy(s_state.upload_stage, sizeof(s_state.upload_stage), "codec_process");
                xSemaphoreGive(s_lock);
                dispose_voice_encoder();
                upload_failure("Opus编码失败[codec_process]，请查看网页编码错误码；本帧尚未发送。"); return;
            }
            if (send_audio_packet(s_voice_encoded, out.encoded_bytes, NULL) != ESP_OK) {
                if (atomic_load(&s_control)) return; /* Intentional cancel, not an upload error. */
                tx = sync_audio_progress();
                if (tx.failed) audio_transport_failure(tx);
                else upload_failure("音频发送队列不可用[tx_enqueue]，连接可能已关闭；请查看网页连接错误码。");
                return;
            }
        }
        if (done) {
            tx = sync_audio_progress();
            if (tx.failed) { audio_transport_failure(tx); return; }
            /* listen/stop must follow actual socket completion, not enqueue. */
            if (tx.pending) return;
            if (!listen_state("stop")) {
                upload_failure("实时语音结束消息发送失败，请重试。"); return;
            }
            unsigned frames;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            frames = s_state.audio_frames;
            s_state.recording = false;
            if (s_state.voice_auto) {
                ++s_state.local_endpoints;
                chat_text_copy(s_state.endpoint_source, sizeof(s_state.endpoint_source), "local_fallback");
            } else chat_text_copy(s_state.endpoint_source, sizeof(s_state.endpoint_source), "manual_stop");
            xSemaphoreGive(s_lock);
            stream_reset();
            dialog_guard_wait(&s_dialog, esp_timer_get_time());
            phase("thinking", "语音已实时送达，正在等待小智回答……");
            tft_demo_show_text("等待小智回答", s_state.question);
            ESP_LOGI(TAG, "Live microphone stream completed (%u Opus frames)", frames);
            return;
        }
        if (!samples) return;
        if (esp_timer_get_time()-batch_started >= 20000) break;
    }
    xiaozhi_chat_stream_progress();
}

static void send_question(void)
{
    s_pending = false;
    s_tts_done = s_audio_error = s_audio_seen = false;
    speaker_output_cancel();
    s_suppress_tts_until_stt = false;
    dialog_guard_input(&s_dialog, esp_timer_get_time());
    bool voice = s_pending_pcm != NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.voice_auto = false;
    chat_text_copy(s_state.endpoint_source, sizeof(s_state.endpoint_source), voice ? "manual_stop" : "local_tts");
    xSemaphoreGive(s_lock);
    phase(voice ? "sending_voice" : "synthesizing", voice ? "正在发送麦克风录音给小智……" : "正在本地合成中文语音，并发送给小智……");
    tft_demo_show_text("正在发送问题", voice ? "录音已结束，正在发送。\n\n稍后显示小智识别结果和回答。" : s_state.question);
    if (!listen_state("start")) {failure("小智语音输入通道启动失败，请重连。");return;}
    unsigned frames=0;
    esp_err_t err = voice ? voice_input_send_pcm(s_pending_pcm, s_pending_samples, send_audio_packet, NULL, &frames)
                         : local_speech_send(s_state.question,send_audio_packet,NULL,&frames);
    free(s_pending_pcm); s_pending_pcm = NULL; s_pending_samples = 0;
    if (err!=ESP_OK) {
        close_ws();failure(voice ? "麦克风录音编码或发送失败，请检查网络后再试。" : "本地中文语音转换失败。请检查声音数据已烧录，并使用中文问题。");return;
    }
    if (!listen_state("stop")) {failure("小智语音输入结束消息发送失败，请重试。");return;}
    dialog_guard_wait(&s_dialog, esp_timer_get_time());
    phase("thinking", "已发送，正在等待小智回答……");
    tft_demo_show_text("等待小智回答", s_state.question);
    ESP_LOGI(TAG, "Question sent as %s Opus (%u frames, turn=%u)", voice ? "microphone" : "local TTS", frames, s_state.turn);
}

static void answer_complete(void)
{
    s_tts_done = false;
    s_dialog = (dialog_guard_t){0};
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool empty = !*s_state.answer;
    s_state.busy = false;
    xSemaphoreGive(s_lock);
    if (empty) failure("服务端结束了本轮，但没有返回文字字幕。请检查官网模型设置后重试。");
    else {
        wake_voice_reply_finished();
        phase("ready", s_audio_error || !s_audio_seen || !speaker_output_succeeded()
            ? "回答文字已显示，但语音未完整播放。请看网页功放状态，或先测试提示音。"
            : "语音回答完成。可继续提问，或用翻页按钮阅读屏幕。");
        ESP_LOGI(TAG, "Answer complete; speaker DMA drained");
    }
}

/* The cloud can finish auto input before our conservative local silence timer.
 * Upstream switches from listening to speaking on TTS start; accepting an
 * utterance STT also lets tools/LLM work without recording background speech.
 * Runs on the chat worker, never the WebSocket or AFE callback. */
static bool finish_server_auto_input(const char *source)
{
    if (!s_voice_stream_active || s_dialog.stage != DIALOG_INPUT ||
        s_suppress_tts_until_stt || atomic_load(&s_control) || atomic_load(&s_interrupt_requested)) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool automatic = s_state.voice_auto && s_state.busy;
    xSemaphoreGive(s_lock);
    if (!automatic) return false;
    /* Serialize release with I2S/AFE, discard only the no-longer-needed input
     * tail. No extra listen/stop: the server has already ended this utterance. */
    stream_reset();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.recording = false;
    s_state.tx_pending = 0;
    ++s_state.server_endpoints;
    chat_text_copy(s_state.endpoint_source, sizeof(s_state.endpoint_source), source);
    xSemaphoreGive(s_lock);
    dialog_guard_wait(&s_dialog, esp_timer_get_time());
    phase("thinking", "云端已自动结束本句，正在准备回答……");
    ESP_LOGI(TAG, "Automatic utterance ended by %s", source);
    return true;
}

static void handle_json(const char *text)
{
    if (!text) return;
    cJSON *root = cJSON_Parse(text);
    if (!root) { ESP_LOGW(TAG, "Ignoring malformed service JSON"); return; }
    const char *type = string_field(root, "type");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_state.last_event,sizeof(s_state.last_event),"%s %s",type,string_field(root,"state"));
    ++s_state.revision;
    xSemaphoreGive(s_lock);
    if (!strcmp(type, "mcp")) {
        cJSON *payload = cJSON_GetObjectItemCaseSensitive(root, "payload");
        bool tool_call = !strcmp(string_field(payload, "method"), "tools/call");
        int64_t tool_started = esp_timer_get_time();
        cJSON *reply = device_mcp_handle(payload);
        if (reply) {
            cJSON *message = device_mcp_wrap_reply(reply, s_session);
            if (message) {
                bool sent = ws_send(message); /* Owns the envelope and its reply payload. */
                device_mcp_note_reply(sent);
                if (!sent) ESP_LOGW(TAG, "MCP response could not be sent");
            }
        }
        if (tool_call) dialog_guard_tool_done(&s_dialog, esp_timer_get_time() - tool_started);
    } else if (!strcmp(type, "hello")) {
        cJSON *audio = cJSON_GetObjectItemCaseSensitive(root, "audio_params");
        cJSON *rate = cJSON_GetObjectItemCaseSensitive(audio, "sample_rate");
        cJSON *duration = cJSON_GetObjectItemCaseSensitive(audio, "frame_duration");
        cJSON *channels = cJSON_GetObjectItemCaseSensitive(audio, "channels");
        const char *format = string_field(audio, "format");
        s_server_rate = cJSON_IsNumber(rate) && rate->valueint > 0 ? rate->valueint : 24000;
        s_server_frame_ms = cJSON_IsNumber(duration) && duration->valueint > 0 ? duration->valueint : 60;
        s_audio_supported = (!*format || !strcmp(format, "opus")) &&
            (!cJSON_IsNumber(channels) || channels->valueint == 1);
        chat_text_copy(s_session, sizeof(s_session), string_field(root, "session_id"));
        s_hello = true;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_state.connected = true;
        bool recording = s_state.recording;
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "XiaoZhi session established");
        if (s_voice_stream_pending) start_voice_stream();
        else if (s_pending) send_question();
        else if (recording) phase("recording", voice_input_auto_recording()
            ? "自动录音中：云端自动断句，本地静音两秒兜底。" : "正在录音，松开 PTT1 后发送给小智。");
        else {
            phase("ready", "小智已连接。按住底板 PTT1 说话、松开发送，也可继续网页输入。");
            tft_demo_show_text("小智语音终端", "连接成功！\n\n按住 PTT1 边说边传，松开结束。\n播放时再按 PTT1 可打断。\n小智用喇叭回答，同时显示文字。\n\nSW4 音量加\nSW5 音量减\nSW7/BOOT 下一页\nSW6 麦克风开关\nSW8 语音模式切换\nSW9 摄像头开关。");
        }
    } else if (!strcmp(type,"stt")) {
        if (s_dialog.stage == DIALOG_IDLE) { cJSON_Delete(root); return; }
        /* Protocol STT is an utterance result. If a service explicitly marks
         * a provisional result, show it but do not end capture on it. */
        const cJSON *final = cJSON_GetObjectItemCaseSensitive(root, "final");
        const cJSON *is_final = cJSON_GetObjectItemCaseSensitive(root, "is_final");
        bool provisional = cJSON_IsFalse(final) || cJSON_IsFalse(is_final);
        if (*string_field(root, "text") && !provisional) finish_server_auto_input("server_stt");
        s_suppress_tts_until_stt = false;
        xSemaphoreTake(s_lock,portMAX_DELAY);
        chat_text_copy(s_state.recognized_question,sizeof(s_state.recognized_question),string_field(root,"text"));
        if (s_state.voice) chat_text_copy(s_state.question, sizeof(s_state.question), string_field(root, "text"));
        ++s_state.revision;
        xSemaphoreGive(s_lock);
    } else if (!strcmp(type, "tts")) {
        if (!strcmp(string_field(root, "state"), "start")) finish_server_auto_input("server_tts");
        if (atomic_load(&s_interrupt_requested) || atomic_load(&s_control) ||
            s_suppress_tts_until_stt || s_voice_stream_active ||
            (s_dialog.stage != DIALOG_WAIT_REPLY && s_dialog.stage != DIALOG_REPLY)) {
            cJSON_Delete(root);
            return;
        }
        const char *state = string_field(root, "state");
        const char *sentence = string_field(root, "text");
        if (!strcmp(state, "start")) {
            if (s_dialog.stage == DIALOG_REPLY) { cJSON_Delete(root); return; }
            s_tts_done = s_audio_seen = false;
            s_audio_error = !s_audio_supported ||
                speaker_output_begin(s_server_rate, s_server_frame_ms) != ESP_OK;
            phase("answering", "小智正在回答……");
            dialog_guard_reply(&s_dialog, esp_timer_get_time());
        } else if (!strcmp(state, "sentence_start") && *sentence) {
            dialog_guard_progress(&s_dialog, esp_timer_get_time());
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (!chat_text_append(s_state.answer, sizeof(s_state.answer), sentence, true)) s_state.truncated = true;
            ++s_state.revision;
            tft_demo_show_text("小智回答", s_state.answer);
            xSemaphoreGive(s_lock);
            ESP_LOGI(TAG, "Answer subtitle received (%u bytes)", (unsigned)strlen(sentence));
        } else if (!strcmp(state, "stop")) {
            speaker_output_end();
            s_tts_done = true;
            dialog_guard_drain(&s_dialog, esp_timer_get_time(), speaker_output_progress());
            if (!speaker_output_busy()) answer_complete();
            else phase("playing", "回答文字已收到，喇叭正在播完剩余语音……");
        }
    } else if (!strcmp(type, "alert") || !strcmp(type, "error")) {
        const char *message = string_field(root, "message");
        if (!*message) message = string_field(root, "text");
        failure(*message ? message : "小智服务端返回错误，请检查官网的设备和模型配置。");
    }
    cJSON_Delete(root);
}

static unsigned service_control(void)
{
    unsigned control = atomic_exchange(&s_control, 0);
    if (!control) return 0;
    atomic_store(&s_cleanup, true);
    ++s_input_epoch; /* Discard queued starts/text/PCM from the cancelled turn. */
    wake_voice_end_conversation();
    voice_input_cancel();
    if (s_voice_stream_active || s_voice_stream_pending || s_voice_encoder || s_upload_guard.requested)
        stream_reset();
    speaker_output_cancel();
    s_dialog = (dialog_guard_t){0};
    s_tts_done = s_audio_error = s_audio_seen = false;
    free(s_pending_pcm); s_pending_pcm = NULL; s_pending_samples = 0;
    close_ws(); s_pending = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.busy = s_state.recording = s_state.voice_connecting = s_state.voice_uploading = false;
    ++s_state.manual_cancels;
    if (control & CONTROL_RESET) {
        s_state.question[0] = s_state.answer[0] = s_state.recognized_question[0] = 0;
        s_state.truncated = false;
        ++s_state.turn;
    }
    xSemaphoreGive(s_lock);
    phase("ready", "上一轮已取消。可重新按住 PTT1 说话，或等待语音唤醒。");
    tft_demo_show_text("对话已结束", "上一轮已取消。\n\n可以重新按住 PTT1 说话。\n语音模式开启时，请再次说：\n你好，小智。");
    atomic_store(&s_cleanup, false);
    return control;
}

static void check_dialog_health(int64_t now)
{
    if (atomic_load(&s_interrupt_requested) || atomic_load(&s_control)) return;
    /* The external mail tool captures through HTTP, not device MCP callbacks.
     * Allow its accepted 22-second capture without expiring the voice reply.
     * Only a new capture grants time; the existing per-turn 45-second cap
     * still applies. HTTP polling, keepalives and ordinary mail cannot extend it. */
    if (atomic_exchange(&s_mail_photo_started, false)) dialog_guard_tool_start(&s_dialog, now, 22000000);
    dialog_health_t health = dialog_guard_check(&s_dialog, now, speaker_output_progress());
    xSemaphoreTake(s_lock, portMAX_DELAY);
    chat_text_copy(s_state.dialog_stage, sizeof(s_state.dialog_stage), dialog_guard_stage_name(s_dialog.stage));
    s_state.wait_ms = s_dialog.stage == DIALOG_WAIT_REPLY && now > s_dialog.started_us
        ? (unsigned)((now - s_dialog.started_us) / 1000) : 0;
    s_state.transport_closing = s_retired_ws != NULL;
    s_state.queue_depth = uxQueueMessagesWaiting(s_queue);
    if (health != DIALOG_OK) {
        ++s_state.recoveries;
        if (health == DIALOG_WAIT_TIMEOUT) ++s_state.reply_timeouts;
        if (health == DIALOG_REPLY_STALLED) ++s_state.reply_stalls;
        if (health == DIALOG_PLAYBACK_STALLED) ++s_state.playback_stalls;
        chat_text_copy(s_state.last_recovery, sizeof(s_state.last_recovery),
            health == DIALOG_WAIT_TIMEOUT ? "等待回答30秒未开始，已释放本轮并重建连接。"
            : health == DIALOG_REPLY_STALLED ? "回答连续15秒无有效字幕/音频，已释放本轮并重建连接。"
            : "播放连续4秒无输出进展，已清理播放和对话状态。");
    }
    xSemaphoreGive(s_lock);
    if (health != DIALOG_OK) {
        ++s_input_epoch;
        failure(s_state.last_recovery);
        close_ws();
    }
}

void xiaozhi_chat_mail_photo_started(void)
{
    atomic_store(&s_mail_photo_started, true);
}

static void chat_task(void *argument)
{
    (void)argument;
    bool was_wifi = false, need_config = true, ntp_started = false;
    int64_t next_check = 0;
    int64_t last_iteration = esp_timer_get_time();
    for (;;) {
        bool wifi = wifi_up();
        int64_t now = esp_timer_get_time();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        unsigned gap_ms = (unsigned)((now - last_iteration) / 1000);
        if (gap_ms > s_state.worker_gap_ms) s_state.worker_gap_ms = gap_ms;
        xSemaphoreGive(s_lock);
        last_iteration = now;
        unsigned control = service_control();
        if (control & CONTROL_RETRY) { need_config = true; next_check = 0; }
        reap_ws();
        if (s_open_requested && !start_ws_transport()) failure("小智连接启动失败，请检查网络后重试。");
        if (!wifi && was_wifi) {
            failure("Wi-Fi 已断开，恢复联网后会自动重新连接。");
            close_ws();
            need_config = true;
        }
        if (wifi && !was_wifi) { need_config = true; next_check = 0; }
        was_wifi = wifi;
        if (wifi && !ntp_started) {
            esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
            ntp_started = esp_netif_sntp_init(&config) == ESP_OK;
            phase("time_sync", "联网成功，正在校准时间……");
            tft_demo_show_text("正在联网", "Wi-Fi 已连接。\n正在校准时间并查询小智设备状态，请稍候。");
        }
        if (wifi && need_config && now >= next_check) {
            if (time(NULL) < 1700000000) {
                next_check = now + 2000000;
            } else {
                int result = check_device();
                need_config = result != 1;
                next_check = esp_timer_get_time() + (result == 0 ? 5000000 : 15000000);
                if (result == 1 && !open_ws()) failure("小智连接任务启动失败，请重连。");
            }
        }
        job_t job;
        if (xQueueReceive(s_queue, &job, pdMS_TO_TICKS(200)) == pdTRUE) {
            control = service_control();
            if (control & CONTROL_RETRY) { need_config = true; next_check = 0; }
            if (job.type >= WS_UP && job.generation != s_generation) { free(job.text); free(job.audio); continue; }
            if ((job.type == JOB_SEND || job.type == JOB_VOICE || job.type == JOB_STREAM_START) &&
                job.generation != atomic_load(&s_input_epoch)) {
                free(job.text); free(job.pcm); free(job.audio); continue;
            }
            if (job.type == JOB_SEND || job.type == JOB_VOICE) {
                if (job.type == JOB_VOICE) {
                    free(s_pending_pcm); s_pending_pcm = job.pcm; s_pending_samples = job.samples; job.pcm = NULL;
                }
                s_pending = true;
                if (s_hello && s_ws && esp_websocket_client_is_connected(s_ws)) send_question();
                else if (!open_ws()) failure("小智连接失败，请重连后重试。");
            } else if (job.type == JOB_STREAM_START) {
                start_voice_stream();
            } else if (job.type == JOB_STREAM_PROGRESS) {
                progress_voice_stream();
            } else if (job.type == JOB_WAKE_INIT) {
                wake_voice_initialize_on_internal_task();
            } else if (job.type == JOB_WAKE || job.type == JOB_FOLLOWUP) {
                bool followup = job.type == JOB_FOLLOWUP;
                bool started = false;
                if (wake_voice_auto_request_valid(followup, job.generation)) {
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    bool idle=s_state.wifi&&s_state.bound&&!s_state.busy&&!s_state.recording;
                    xSemaphoreGive(s_lock);
                    if (idle&&!speaker_output_busy()&&wake_voice_listening()) {
                        esp_err_t err = followup ? voice_input_record_followup() : voice_input_record_auto();
                        started = err == ESP_OK;
                        if (!started) phase("ready","自动录音未开始，请查看唤醒状态或使用 PTT1。");
                    }
                }
                if (!started) wake_voice_auto_request_failed(followup, job.generation);
                atomic_store(&s_wake_pending, false);
            } else if (job.type == JOB_DEMO) {
                tft_demo_show_text("中文显示测试", "你好，世界！\n这是一块 ESP32-S3。\n\n屏幕：ST7735S\n分辨率：128×160\n中文、数字 123、标点。\n\n这是显示测试，未向小智发送问题。\nBOOT 键或网页按钮可以翻页。");
            } else if (job.type == WS_UP) send_hello();
            else if (job.type == WS_JSON) handle_json(job.text);
            else if (job.type == WS_AUDIO) {
                const uint8_t *opus = NULL; size_t size = 0;
                if (atomic_load(&s_interrupt_requested) || s_suppress_tts_until_stt ||
                    s_voice_stream_active || s_dialog.stage != DIALOG_REPLY) {
                    /* Drop packets still in flight from the interrupted reply. */
                } else if (audio_wire_view(s_protocol, job.audio, job.audio_size, &opus, &size)) {
                    if (speaker_output_push(opus, size) == ESP_OK) {
                        s_audio_seen = true;
                        dialog_guard_progress(&s_dialog, esp_timer_get_time());
                    }
                    else s_audio_error = true;
                } else s_audio_error = true;
            }
            else if (job.type == WS_DOWN) {
                wake_voice_end_conversation();
                bool busy, recording;
                xSemaphoreTake(s_lock, portMAX_DELAY); busy = s_state.busy; recording = s_state.recording; xSemaphoreGive(s_lock);
                bool was_streaming = s_voice_stream_active || s_voice_stream_pending;
                if (was_streaming) {
                    ws_audio_stats_t tx = sync_audio_progress();
                    if (tx.failed) audio_transport_failure(tx);
                    else upload_failure("小智连接已断开[transport_closed]，本轮已停止；网页保留底层错误码。");
                }
                else if (recording || ((busy || s_pending) && !s_tts_done)) {
                    failure("小智连接中断，本次请求没有完成，请重新提问。");
                    close_ws();
                }
                else {
                    close_ws();
                    xSemaphoreTake(s_lock,portMAX_DELAY);
                    bool error = !strcmp(s_state.phase,"error");
                    xSemaphoreGive(s_lock);
                    if (!error && !s_tts_done) phase("idle", "会话已结束，下次提问会自动连接。");
                }
            } else if (job.type == WS_OVERFLOW) failure("服务端单条消息超出缓冲区，请重试较短问题。");
            free(job.text);
            free(job.pcm);
            free(job.audio);
        }
        if (atomic_exchange(&s_event_overflow, false)) {
            failure("语音接收队列超出缓冲区，本次已停止。请重试较短问题。"); close_ws();
        }
        if ((s_voice_stream_active || s_voice_stream_pending) && !atomic_load(&s_stream_progress_queued))
            progress_voice_stream();
        if (s_tts_done && !atomic_load(&s_interrupt_requested) &&
            !s_voice_stream_active && !speaker_output_busy()) answer_complete();
        now = esp_timer_get_time();
        check_dialog_health(now);
        if ((s_ws || s_open_requested) && !s_hello && now > s_deadline) {
            failure("连接小智超过20秒，已释放本轮；请检查网络后重试。");
            close_ws();
        }
    }
}

esp_err_t xiaozhi_chat_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(192, sizeof(job_t));
    s_rx = external_alloc(JSON_LIMIT);
    if (!s_lock || !s_queue || !s_rx) return ESP_ERR_NO_MEM;
    esp_err_t err = identity_init();
    if (err != ESP_OK) return err;
    camera_vision_identity(s_state.mac, s_state.uuid);
    phase("wifi", "等待连接 Wi-Fi……");
    tft_demo_show_text("小智文字终端", "等待连接 Wi-Fi。\n\n联网后请用手机访问串口日志中的板子地址。\n\n首次使用需要在小智官网绑定设备。");
    ESP_LOGI(TAG, "Text terminal identity ready: %s", s_state.mac);
    return xTaskCreate(chat_task, "xiaozhi_chat", 32768, NULL, 3, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void xiaozhi_chat_wifi(bool connected)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state.wifi != connected) ++s_state.revision;
    s_state.wifi = connected;
    xSemaphoreGive(s_lock);
    if (!connected) voice_input_cancel();
}

char *xiaozhi_chat_state_json(void)
{
    if (!s_lock) return external_copy("{\"phase\":\"error\",\"hint\":\"聊天服务未启动\"}");
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    cJSON_AddStringToObject(root, "phase", s_state.phase);
    cJSON_AddStringToObject(root, "hint", s_state.hint);
    cJSON_AddStringToObject(root, "last_event", s_state.last_event);
    cJSON_AddStringToObject(root, "activation_code", s_state.code);
    cJSON_AddStringToObject(root, "device_id", s_state.mac);
    cJSON_AddBoolToObject(root, "wifi", s_state.wifi);
    cJSON_AddBoolToObject(root, "bound", s_state.bound);
    cJSON_AddBoolToObject(root, "connected", s_state.connected);
    cJSON_AddBoolToObject(root, "busy", s_state.busy);
    cJSON_AddBoolToObject(root, "truncated", s_state.truncated);
    cJSON_AddNumberToObject(root, "revision", s_state.revision);
    cJSON_AddNumberToObject(root, "turn", s_state.turn);
    cJSON_AddStringToObject(root, "question", s_state.question);
    cJSON_AddStringToObject(root, "answer", s_state.answer);
    cJSON_AddStringToObject(root, "recognized_question", s_state.recognized_question);
    cJSON_AddStringToObject(root, "input_transport", s_state.voice ? "inmp441_opus" : "local_chinese_tts_opus");
    cJSON_AddNumberToObject(root,"audio_frames",s_state.audio_frames);
    cJSON_AddNumberToObject(root,"audio_stack_free",s_state.audio_stack_free);
    cJSON_AddBoolToObject(root,"voice_connecting",s_state.voice_connecting);
    cJSON_AddBoolToObject(root,"voice_uploading",s_state.voice_uploading);
    cJSON *endpoint = cJSON_AddObjectToObject(root, "voice_endpoint");
    cJSON_AddStringToObject(endpoint, "mode", s_state.voice_auto ? "auto" : "manual");
    cJSON_AddStringToObject(endpoint, "last_source", s_state.endpoint_source);
    cJSON_AddNumberToObject(endpoint, "server_turns", s_state.server_endpoints);
    cJSON_AddNumberToObject(endpoint, "local_fallback_turns", s_state.local_endpoints);
    cJSON_AddNumberToObject(endpoint, "fallback_silence_ms", 2000);
    cJSON_AddNumberToObject(root,"voice_upload_failures",s_state.upload_failures);
    cJSON_AddNumberToObject(root,"voice_last_send_ms",s_state.last_send_ms);
    cJSON_AddStringToObject(root,"voice_last_upload_error",s_state.last_upload_error);
    cJSON *tx = cJSON_AddObjectToObject(root, "audio_tx");
    cJSON_AddStringToObject(tx, "mode", "bounded_queue_existing_ws_task");
    cJSON_AddNumberToObject(tx, "capacity_frames", WS_AUDIO_QUEUE_FRAMES);
    cJSON_AddNumberToObject(tx, "pending_frames", s_state.tx_pending);
    cJSON_AddNumberToObject(tx, "dropped_frames", s_state.tx_dropped);
    cJSON_AddNumberToObject(tx, "lock_retries", s_state.tx_lock_retries);
    cJSON_AddNumberToObject(tx, "lock_ms", s_state.tx_lock_ms);
    cJSON_AddNumberToObject(tx, "write_ms", s_state.tx_write_ms);
    cJSON_AddNumberToObject(tx, "result", s_state.tx_result);
    cJSON_AddNumberToObject(tx, "returned_bytes", s_state.tx_returned);
    cJSON_AddNumberToObject(tx, "errno", s_state.tx_errno);
    cJSON_AddNumberToObject(tx, "tls_error", s_state.tx_tls);
    cJSON_AddNumberToObject(tx, "codec_result", s_state.codec_result);
    cJSON_AddStringToObject(tx, "failure_stage", s_state.upload_stage);
    cJSON_AddNumberToObject(tx, "transport_type", s_state.transport_type);
    cJSON_AddNumberToObject(tx, "transport_errno", s_state.transport_errno);
    cJSON_AddNumberToObject(tx, "transport_tls", s_state.transport_tls);
    cJSON *dialog = cJSON_AddObjectToObject(root, "dialog");
    cJSON_AddStringToObject(dialog, "stage", s_state.dialog_stage);
    cJSON_AddNumberToObject(dialog, "wait_ms", s_state.wait_ms);
    cJSON_AddNumberToObject(dialog, "recoveries", s_state.recoveries);
    cJSON_AddNumberToObject(dialog, "reply_timeouts", s_state.reply_timeouts);
    cJSON_AddNumberToObject(dialog, "reply_stalls", s_state.reply_stalls);
    cJSON_AddNumberToObject(dialog, "playback_stalls", s_state.playback_stalls);
    cJSON_AddNumberToObject(dialog, "manual_cancels", s_state.manual_cancels);
    cJSON_AddNumberToObject(dialog, "max_worker_gap_ms", s_state.worker_gap_ms);
    cJSON_AddNumberToObject(dialog, "queue_depth", s_state.queue_depth);
    cJSON_AddBoolToObject(dialog, "transport_closing", s_state.transport_closing);
    cJSON_AddStringToObject(dialog, "last_recovery", s_state.last_recovery);
    xSemaphoreGive(s_lock);
    baseboard_io_add_state(root);
    speaker_output_add_state(root);
    camera_preview_add_state(root);
    wake_voice_add_state(root);
    crash_diagnostics_add_state(root);
    device_mcp_add_state(root);
    cJSON_AddStringToObject(root, "firmware_version", APP_VERSION);
    cJSON_AddNumberToObject(root, "free_internal_heap", heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(root, "largest_internal_block", heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(root, "free_dma_heap", heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    cJSON_AddNumberToObject(root, "largest_dma_block", heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    cJSON_AddNumberToObject(root, "free_psram", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(root, "largest_psram_block", heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(root, "last_reset_reason", esp_reset_reason());
    cJSON_AddNumberToObject(root, "tts_stage", local_speech_last_stage());
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

esp_err_t xiaozhi_chat_submit(const char *message)
{
    if (!s_lock || !s_queue || !message || !*message || strlen(message) > QUESTION_LIMIT || !chat_utf8_valid(message))
        return ESP_ERR_INVALID_ARG;
    bool visible = false;
    for (const unsigned char *p = (const unsigned char *)message; *p; ++p) if (*p > 32) visible = true;
    if (!visible) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_state.wifi || !s_state.bound || s_state.busy || speaker_output_busy() ||
        atomic_load(&s_control) || atomic_load(&s_cleanup)) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    char old_phase[sizeof(s_state.phase)], old_hint[sizeof(s_state.hint)];
    memcpy(old_phase, s_state.phase, sizeof(old_phase));
    memcpy(old_hint, s_state.hint, sizeof(old_hint));
    /* The worker reads the question only after receiving this queued job. */
    job_t job = {.type = JOB_SEND, .generation = ++s_input_epoch};
    s_state.busy = true;
    s_state.voice = s_state.recording = false;
    chat_text_copy(s_state.question, sizeof(s_state.question), message);
    s_state.answer[0] = 0;
    s_state.recognized_question[0]=0;
    s_state.audio_frames=0;
    s_state.truncated = false;
    ++s_state.turn; ++s_state.revision;
    chat_text_copy(s_state.phase, sizeof(s_state.phase), "queued");
    chat_text_copy(s_state.hint, sizeof(s_state.hint), "问题已提交……");
    bool queued = xQueueSend(s_queue, &job, 0) == pdTRUE;
    if (!queued) {
        s_state.busy = false;
        memcpy(s_state.phase, old_phase, sizeof(old_phase));
        memcpy(s_state.hint, old_hint, sizeof(old_hint));
    }
    xSemaphoreGive(s_lock);
    return queued ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t xiaozhi_chat_action(const char *action)
{
    if (!s_queue) return ESP_ERR_INVALID_STATE;
    if (!strcmp(action, "reset") || !strcmp(action, "retry")) {
        atomic_fetch_or(&s_control, !strcmp(action, "reset") ? CONTROL_RESET : CONTROL_RETRY);
        voice_input_cancel(); speaker_output_cancel();
        return ESP_OK;
    }
    if (strcmp(action, "demo")) return ESP_ERR_INVALID_ARG;
    job_t job = {.type = JOB_DEMO};
    return xQueueSend(s_queue, &job, 0) == pdTRUE ? ESP_OK : ESP_ERR_NO_MEM;
}

void xiaozhi_chat_cancel_turn(void)
{
    if (!s_lock || !s_queue) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool active = s_state.busy || s_state.recording;
    if (active) atomic_fetch_or(&s_control, CONTROL_CANCEL);
    xSemaphoreGive(s_lock);
    voice_input_cancel();
    if (active) speaker_output_cancel();
}

esp_err_t xiaozhi_chat_test_speaker(void)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = s_state.busy ? ESP_ERR_INVALID_STATE : speaker_output_test();
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t xiaozhi_chat_begin_voice(bool automatic, bool *streaming)
{
    if (!s_lock || !s_queue || !streaming) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool can_interrupt = !automatic && s_state.busy && !s_state.recording;
    if (!s_state.wifi || !s_state.bound || (s_state.busy && !can_interrupt) ||
        (speaker_output_busy() && !can_interrupt) || atomic_load(&s_control) || atomic_load(&s_cleanup)) {
        xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE;
    }
    *streaming = true; /* Connect at capture start, then drain early PCM without replay pacing. */
    if (can_interrupt) {
        /* The loudspeaker is stopped after the PCM buffer and start job are
         * committed, so an allocation failure leaves the old reply intact. */
        atomic_store(&s_interrupt_requested, true);
    }
    s_state.busy = s_state.voice = s_state.recording = true;
    s_state.voice_auto = automatic;
    s_state.endpoint_source[0] = 0;
    s_state.truncated = false; s_state.audio_frames = 0;
    s_state.tx_pending = s_state.tx_dropped = s_state.tx_lock_retries = 0;
    s_state.tx_lock_ms = s_state.tx_write_ms = s_state.last_send_ms = 0;
    s_state.tx_result = s_state.tx_returned = s_state.tx_errno = s_state.tx_tls = s_state.codec_result = 0;
    s_state.upload_stage[0] = 0;
    s_state.answer[0] = s_state.recognized_question[0] = 0;
    chat_text_copy(s_state.question, sizeof(s_state.question), "（麦克风录音，等待识别）");
    chat_text_copy(s_state.phase, sizeof(s_state.phase), "recording");
    chat_text_copy(s_state.hint, sizeof(s_state.hint), !s_state.connected
        ? "开始录音并立即重连小智，连接后直接上传暂存语音。"
        : automatic ? "自动录音：实时上传，由云端自动断句；本地静音两秒兜底，最长20秒。"
        : "语音实时上传中，松开 PTT1 后结束。");
    ++s_state.turn; ++s_state.revision;
    ++s_input_epoch;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t xiaozhi_chat_stream_start(void)
{
    if (!s_queue) return ESP_ERR_INVALID_STATE;
    job_t job = {.type = JOB_STREAM_START, .generation = atomic_load(&s_input_epoch)};
    if (xQueueSendToFront(s_queue, &job, 0) != pdTRUE) return ESP_ERR_NO_MEM;
    if (atomic_load(&s_interrupt_requested)) speaker_output_cancel();
    return ESP_OK;
}

void xiaozhi_chat_stream_progress(void)
{
    if (!s_queue || atomic_exchange(&s_stream_progress_queued, true)) return;
    job_t job = {.type = JOB_STREAM_PROGRESS};
    if (xQueueSend(s_queue, &job, 0) != pdTRUE)
        atomic_store(&s_stream_progress_queued, false);
}

static esp_err_t queue_auto_voice(bool followup)
{
    if (!s_lock || !s_queue) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool allowed = s_state.wifi && s_state.bound && !s_state.busy && !s_state.recording;
    xSemaphoreGive(s_lock);
    unsigned token = wake_voice_auto_request_token(followup);
    if (!allowed || speaker_output_busy() || !wake_voice_listening() ||
        !wake_voice_auto_request_valid(followup, token)) return ESP_ERR_INVALID_STATE;
    if (atomic_exchange(&s_wake_pending, true)) return ESP_ERR_INVALID_STATE;
    job_t job = {.type = followup ? JOB_FOLLOWUP : JOB_WAKE, .generation = token};
    if (xQueueSend(s_queue, &job, 0) != pdTRUE) {
        atomic_store(&s_wake_pending, false); return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t xiaozhi_chat_wake_voice(void) { return queue_auto_voice(false); }
esp_err_t xiaozhi_chat_continue_voice(void) { return queue_auto_voice(true); }

esp_err_t xiaozhi_chat_schedule_wake_init(void)
{
    if (!s_queue) return ESP_ERR_INVALID_STATE;
    job_t job = {.type = JOB_WAKE_INIT};
    return xQueueSend(s_queue, &job, 0) == pdTRUE ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t xiaozhi_chat_submit_voice(int16_t *pcm, size_t samples)
{
    if (!pcm || samples < VOICE_RATE / 3 || samples > VOICE_RATE * VOICE_MAX_SECONDS) return ESP_ERR_INVALID_ARG;
    if (!s_lock || !s_queue) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_state.wifi || !s_state.bound || !s_state.recording) {
        xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE;
    }
    job_t job = {.type = JOB_VOICE, .generation = atomic_load(&s_input_epoch), .pcm = pcm, .samples = samples};
    bool queued = xQueueSend(s_queue, &job, 0) == pdTRUE;
    if (queued) {
        s_state.recording = false;
        chat_text_copy(s_state.phase, sizeof(s_state.phase), "queued");
        chat_text_copy(s_state.hint, sizeof(s_state.hint), "录音完成，准备发送给小智……");
        ++s_state.revision;
    }
    xSemaphoreGive(s_lock);
    return queued ? ESP_OK : ESP_ERR_NO_MEM;
}

void xiaozhi_chat_cancel_voice(const char *hint)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool cancelled = s_state.recording;
    if (cancelled) {
        atomic_store(&s_interrupt_requested, false);
        s_state.recording = s_state.busy = false;
        chat_text_copy(s_state.phase, sizeof(s_state.phase), "ready");
        chat_text_copy(s_state.hint, sizeof(s_state.hint), hint);
        ++s_state.revision;
    }
    xSemaphoreGive(s_lock);
    if (cancelled) {
        wake_voice_end_conversation();
        tft_demo_show_text("录音提示", hint);
    }
}

void xiaozhi_chat_flags(bool *wifi, bool *busy, bool *answering)
{
    *wifi = *busy = *answering = false;
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *wifi = s_state.wifi; *busy = s_state.busy;
    *answering = !strcmp(s_state.phase, "answering");
    xSemaphoreGive(s_lock);
}

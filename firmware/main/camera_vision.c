#include "camera_vision.h"
#include "camera_preview.h"
#include "camera_jpeg.h"
#include "camera_pixels.h"
#include "camera_snapshot_plan.h"
#include "esp_jpeg_enc.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VISION_RESPONSE_LIMIT 16384
typedef struct { char url[1024], token[2048]; } vision_config_t;
static vision_config_t *s_config; /* Chat worker only; never serialized/logged. */
static char s_mac[18], s_uuid[37];
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
typedef struct {
    bool configured, busy, succeeded;
    unsigned requests, successes, failures, width, height, format, bytes, elapsed_ms;
    int http_status;
    esp_err_t error;
    char phase[24];
} vision_state_t;
static vision_state_t s;

static void stage(const char *phase)
{
    portENTER_CRITICAL(&s_lock);
    snprintf(s.phase, sizeof(s.phase), "%s", phase);
    portEXIT_CRITICAL(&s_lock);
}

static void erase_config(void)
{
    if (s_config) {
        volatile unsigned char *p = (volatile unsigned char *)s_config;
        for (size_t i = 0; i < sizeof(*s_config); ++i) p[i] = 0;
        free(s_config); s_config = NULL;
    }
}

void camera_vision_identity(const char *mac, const char *uuid)
{
    snprintf(s_mac, sizeof(s_mac), "%s", mac ? mac : "");
    snprintf(s_uuid, sizeof(s_uuid), "%s", uuid ? uuid : "");
}

void camera_vision_reset_session(void)
{
    erase_config();
    portENTER_CRITICAL(&s_lock); s.configured = false; portEXIT_CRITICAL(&s_lock);
}

void camera_vision_configure(const cJSON *vision)
{
    camera_vision_reset_session();
    const cJSON *url = cJSON_GetObjectItemCaseSensitive(vision, "url");
    const cJSON *token = cJSON_GetObjectItemCaseSensitive(vision, "token");
    if (!cJSON_IsObject(vision) || !cJSON_IsString(url) || !url->valuestring) return;
    const char *address = url->valuestring;
    const char *host = !strncmp(address, "https://", 8) ? address + 8 :
                       !strncmp(address, "http://", 7) ? address + 7 : NULL;
    const char *auth = cJSON_IsString(token) ? token->valuestring : "";
    if (!host || !*host || strchr("/?#:", *host) || strlen(address) >= sizeof(s_config->url) ||
        (token && !cJSON_IsString(token)) || strlen(auth) >= sizeof(s_config->token)) return;
    for (const unsigned char *p = (const unsigned char *)address; *p; ++p)
        if (*p <= 32 || *p == 127) return;
    if (strchr(auth, '\r') || strchr(auth, '\n')) return;
    s_config = heap_caps_calloc(1, sizeof(*s_config), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_config) return;
    memcpy(s_config->url, address, strlen(address) + 1);
    memcpy(s_config->token, auth, strlen(auth) + 1);
    portENTER_CRITICAL(&s_lock); s.configured = true; portEXIT_CRITICAL(&s_lock);
}

static bool write_all(esp_http_client_handle_t http, const void *data, size_t bytes, int64_t deadline)
{
    const char *p = data;
    while (bytes && esp_timer_get_time() < deadline) {
        int remaining = (int)((deadline - esp_timer_get_time()) / 1000);
        if (remaining <= 0) return false;
        esp_http_client_set_timeout_ms(http, remaining < 5000 ? remaining : 5000);
        int n = esp_http_client_write(http, p, bytes > 4096 ? 4096 : bytes);
        if (n <= 0) return false;
        p += n; bytes -= n;
    }
    return bytes == 0;
}

static esp_err_t upload_photo(const char *question, camera_snapshot_t *image, char **response)
{
    char boundary[48], content_type[96], prefix[300], suffix[64];
    snprintf(boundary, sizeof(boundary), "----ESP32S3_%08lx", (unsigned long)esp_random());
    snprintf(content_type, sizeof(content_type), "multipart/form-data; boundary=%s", boundary);
    int first = snprintf(prefix, sizeof(prefix), "--%s\r\nContent-Disposition: form-data; name=\"question\"\r\n\r\n", boundary);
    char file_header[192];
    int file_len = snprintf(file_header, sizeof(file_header), "\r\n--%s\r\nContent-Disposition: form-data; name=\"file\"; filename=\"camera.jpg\"\r\nContent-Type: image/jpeg\r\n\r\n", boundary);
    int last = snprintf(suffix, sizeof(suffix), "\r\n--%s--\r\n", boundary);
    if (first <= 0 || (size_t)first >= sizeof(prefix) || file_len <= 0 || (size_t)file_len >= sizeof(file_header) ||
        last <= 0 || (size_t)last >= sizeof(suffix)) return ESP_ERR_INVALID_SIZE;
    /* ESP-IDF defaults to GET (enum zero). The vision multipart upload must
     * explicitly use POST, matching XiaoZhi's official camera implementation. */
    esp_http_client_config_t config = {.url = s_config->url, .method = HTTP_METHOD_POST, .timeout_ms = 15000,
        .crt_bundle_attach = esp_crt_bundle_attach, .buffer_size = 1024, .buffer_size_tx = 1024,
        .disable_auto_redirect = true};
    esp_http_client_handle_t http = esp_http_client_init(&config);
    if (!http) return ESP_ERR_NO_MEM;
    char *bearer = NULL, *body = NULL;
    esp_err_t error = esp_http_client_set_header(http, "Content-Type", content_type);
    if (error == ESP_OK) error = esp_http_client_set_header(http, "Device-Id", s_mac);
    if (error == ESP_OK) error = esp_http_client_set_header(http, "Client-Id", s_uuid);
    if (*s_config->token) {
        bearer = heap_caps_malloc(strlen(s_config->token) + 8, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!bearer) { error = ESP_ERR_NO_MEM; goto cleanup; }
        sprintf(bearer, "Bearer %s", s_config->token);
        if (error == ESP_OK) error = esp_http_client_set_header(http, "Authorization", bearer);
    }
    stage("uploading");
    int64_t deadline = esp_timer_get_time() + 30000000;
    if (error == ESP_OK) error = esp_http_client_open(http, first + strlen(question) + file_len + image->bytes + last);
    if (error != ESP_OK) goto cleanup;
    if (!write_all(http, prefix, first, deadline) || !write_all(http, question, strlen(question), deadline) ||
        !write_all(http, file_header, file_len, deadline) || !write_all(http, image->data, image->bytes, deadline) ||
        !write_all(http, suffix, last, deadline)) { error = ESP_FAIL; goto cleanup; }
    /* Upload is complete: release the original/native JPEG before cloud inference. */
    free(image->data); image->data = NULL;
    stage("recognizing");
    int remaining = (int)((deadline - esp_timer_get_time()) / 1000);
    if (remaining <= 0) { error = ESP_ERR_TIMEOUT; goto cleanup; }
    esp_http_client_set_timeout_ms(http, remaining);
    if (esp_http_client_fetch_headers(http) < 0) { error = ESP_FAIL; goto cleanup; }
    int code = esp_http_client_get_status_code(http);
    portENTER_CRITICAL(&s_lock); s.http_status = code; portEXIT_CRITICAL(&s_lock);
    if (code != 200) { error = ESP_FAIL; goto cleanup; }
    body = heap_caps_malloc(VISION_RESPONSE_LIMIT + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!body) { error = ESP_ERR_NO_MEM; goto cleanup; }
    size_t used = 0;
    while (used < VISION_RESPONSE_LIMIT && esp_timer_get_time() < deadline) {
        remaining = (int)((deadline - esp_timer_get_time()) / 1000);
        if (remaining <= 0) break;
        esp_http_client_set_timeout_ms(http, remaining < 5000 ? remaining : 5000);
        int n = esp_http_client_read(http, body + used, VISION_RESPONSE_LIMIT - used);
        if (n < 0) { error = ESP_FAIL; goto cleanup; }
        if (!n) break;
        used += n;
    }
    body[used] = 0;
    if (!used || !esp_http_client_is_complete_data_received(http) || used == VISION_RESPONSE_LIMIT ||
        strstr(body, s_config->url) || (*s_config->token && strstr(body, s_config->token))) {
        error = ESP_ERR_INVALID_RESPONSE; goto cleanup;
    }
    cJSON *json = cJSON_Parse(body);
    const cJSON *success = cJSON_GetObjectItemCaseSensitive(json, "success");
    const cJSON *answer = cJSON_GetObjectItemCaseSensitive(json, "result");
    if (!answer) answer = cJSON_GetObjectItemCaseSensitive(json, "text");
    if (!answer) answer = cJSON_GetObjectItemCaseSensitive(json, "content");
    bool has_answer = (cJSON_IsString(answer) && answer->valuestring && *answer->valuestring) ||
                      ((cJSON_IsObject(answer) || cJSON_IsArray(answer)) && answer->child);
    bool valid = cJSON_IsObject(json) && (!success || cJSON_IsTrue(success)) && has_answer;
    cJSON_Delete(json);
    if (!valid) { error = ESP_ERR_INVALID_RESPONSE; goto cleanup; }
    *response = body; body = NULL;
cleanup:
    esp_http_client_close(http); esp_http_client_cleanup(http);
    if (bearer) { memset(bearer, 0, strlen(bearer)); free(bearer); }
    free(body);
    return error;
}

esp_err_t camera_vision_explain(const char *question, char **response)
{
    if (!response || !question || !*question || strlen(question) > 1024) return ESP_ERR_INVALID_ARG;
    *response = NULL;
    portENTER_CRITICAL(&s_lock);
    bool ready = s.configured && !s.busy;
    if (ready) { s.busy = true; ++s.requests; s.http_status = 0; s.width = s.height = s.bytes = s.format = 0; }
    portEXIT_CRITICAL(&s_lock);
    if (!ready || !s_config) return ESP_ERR_INVALID_STATE;
    int64_t started = esp_timer_get_time();
    camera_snapshot_t image = {0};
    stage("capturing");
    esp_err_t error = camera_snapshot_capture(&image, 22000);
    if (error == ESP_OK) {
        portENTER_CRITICAL(&s_lock); s.width = image.width; s.height = image.height; s.format = image.format; portEXIT_CRITICAL(&s_lock);
        stage("encoding");
        error = camera_snapshot_encode_jpeg(&image);
    }
    if (error == ESP_OK) {
        portENTER_CRITICAL(&s_lock); s.bytes = image.bytes; portEXIT_CRITICAL(&s_lock);
        error = upload_photo(question, &image, response);
    }
    free(image.data); /* Also covers encode/TLS/upload failures. */
    portENTER_CRITICAL(&s_lock);
    s.busy = false; s.error = error; s.elapsed_ms = (esp_timer_get_time() - started) / 1000;
    if (error == ESP_OK) { ++s.successes; s.succeeded = true; } else ++s.failures;
    snprintf(s.phase, sizeof(s.phase), "%s", error == ESP_OK ? "success" : "error");
    portEXIT_CRITICAL(&s_lock);
    return error;
}

bool camera_vision_succeeded(void)
{
    portENTER_CRITICAL(&s_lock); bool succeeded = s.succeeded; portEXIT_CRITICAL(&s_lock);
    return succeeded;
}

void camera_vision_add_state(cJSON *root)
{
    vision_state_t snapshot;
    portENTER_CRITICAL(&s_lock); snapshot = s; portEXIT_CRITICAL(&s_lock);
    cJSON *value = cJSON_AddObjectToObject(root, "vision_recognition");
    cJSON_AddBoolToObject(value, "configured", snapshot.configured);
    cJSON_AddBoolToObject(value, "busy", snapshot.busy);
    cJSON_AddBoolToObject(value, "succeeded", snapshot.succeeded);
    cJSON_AddNumberToObject(value, "requests", snapshot.requests);
    cJSON_AddNumberToObject(value, "successes", snapshot.successes);
    cJSON_AddNumberToObject(value, "failures", snapshot.failures);
    cJSON_AddNumberToObject(value, "width", snapshot.width);
    cJSON_AddNumberToObject(value, "height", snapshot.height);
    cJSON_AddNumberToObject(value, "jpeg_bytes", snapshot.bytes);
    cJSON_AddNumberToObject(value, "elapsed_ms", snapshot.elapsed_ms);
    cJSON_AddNumberToObject(value, "http_status", snapshot.http_status);
    cJSON_AddStringToObject(value, "source_format", snapshot.format == CAMERA_FORMAT_MJPEG ? "MJPEG" :
        snapshot.format == CAMERA_FORMAT_YUY2 ? "YUY2" : "");
    cJSON_AddStringToObject(value, "last_error", esp_err_to_name(snapshot.error));
    cJSON_AddStringToObject(value, "phase", *snapshot.phase ? snapshot.phase : "idle");
    cJSON_AddBoolToObject(value, "stored_to_flash", false);
    cJSON_AddBoolToObject(value, "uses_tft_pixels", false);
}

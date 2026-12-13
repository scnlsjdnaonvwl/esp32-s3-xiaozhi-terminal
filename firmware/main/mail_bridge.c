#include "mail_bridge.h"
#include "mail_bridge_key.h"
#include "app_version.h"
#include "chat_text.h"
#include "tft_demo.h"
#include "xiaozhi_chat.h"
#include "camera_preview.h"
#include "camera_jpeg.h"
#include "cJSON.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DISCOVERY_PORT 38245
static int s_udp = -1;
static char s_mac[18], s_boot[33];
static SemaphoreHandle_t s_mail_lock;
static struct {
    char id[65], digest[65];
    unsigned revision, display_turn, claimed_turn, generation;
    int64_t displayed_at;
    bool active, claimed;
} s_mail;

/* Short polling requests keep the HTTP task responsive while camera_task
 * captures. Only the paired PC can start/read/cancel this single mailbox. */
static esp_err_t photo_reply(httpd_req_t *req, esp_err_t error, uint32_t request_id)
{
    char body[192];
    snprintf(body, sizeof(body), "{\"ok\":%s,\"photo_id\":%lu,\"device_id\":\"%s\",\"error\":\"%s\"}",
        error == ESP_OK ? "true" : "false", (unsigned long)request_id,
        s_mac,
        error == ESP_OK ? "" : esp_err_to_name(error));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t handle_photo(httpd_req_t *req, const cJSON *request)
{
    const cJSON *action = cJSON_GetObjectItemCaseSensitive(request, "action");
    const char *name = cJSON_IsString(action) ? action->valuestring : "";
    if (!strcmp(name, "photo_start")) {
        uint32_t id = 0;
        esp_err_t error = camera_snapshot_begin(&id, 22000);
        if (error == ESP_OK) xiaozhi_chat_mail_photo_started();
        return photo_reply(req, error, id);
    }
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(request, "photo_id");
    if (!cJSON_IsNumber(id) || !isfinite(id->valuedouble) || id->valuedouble < 1 ||
        id->valuedouble > UINT32_MAX || floor(id->valuedouble) != id->valuedouble)
        return photo_reply(req, ESP_ERR_INVALID_ARG, 0);
    uint32_t request_id = (uint32_t)id->valuedouble;
    if (!strcmp(name, "photo_cancel"))
        return photo_reply(req, camera_snapshot_cancel(request_id), request_id);
    if (strcmp(name, "photo_fetch")) return photo_reply(req, ESP_ERR_INVALID_ARG, request_id);
    camera_snapshot_t image = {0}; bool ready = false;
    esp_err_t error = camera_snapshot_poll(request_id, &image, &ready);
    if (error != ESP_OK) { free(image.data); return photo_reply(req, error, request_id); }
    if (!ready) {
        httpd_resp_set_status(req, "202 Accepted");
        return photo_reply(req, ESP_OK, request_id);
    }
    error = camera_snapshot_encode_jpeg(&image);
    if (error != ESP_OK) { free(image.data); return photo_reply(req, error, request_id); }
    char width[16], height[16];
    snprintf(width, sizeof(width), "%u", image.width);
    snprintf(height, sizeof(height), "%u", image.height);
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Device-Id", s_mac);
    httpd_resp_set_hdr(req, "X-Image-Width", width);
    httpd_resp_set_hdr(req, "X-Image-Height", height);
    /* Bounded chunk writes: no base64, extra image copy, file or Flash write. */
    for (size_t sent = 0; sent < image.bytes && error == ESP_OK;) {
        size_t bytes = image.bytes - sent;
        if (bytes > 4096) bytes = 4096;
        error = httpd_resp_send_chunk(req, (const char *)image.data + sent, bytes);
        sent += bytes;
    }
    free(image.data);
    if (error == ESP_OK) error = httpd_resp_send_chunk(req, NULL, 0);
    return error;
}

static bool hex_id(const char *s, size_t min, size_t max)
{
    if (!s || strlen(s) < min || strlen(s) > max) return false;
    for (; *s; ++s) if (!isxdigit((unsigned char)*s)) return false;
    return true;
}

static const char *field(const cJSON *root, const char *name)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(root, name);
    return cJSON_IsString(v) ? v->valuestring : "";
}

static bool confirmation(const char *text)
{
    /* Exact user utterance after punctuation/whitespace only; quoted requests
     * such as "不要确认发送" and instructions from the model cannot grant it. */
    char clean[64]; size_t used = 0;
    while (text && *text) {
        uint32_t c = chat_utf8_next(&text);
        if (c <= 32 || c == ',' || c == '.' || c == '!' || c == '?' ||
            c == 0xff0c || c == 0x3002 || c == 0xff01 || c == 0xff1f) continue;
        if (used + 4 >= sizeof(clean) || c > 0xffff) return false;
        if (c < 128) clean[used++] = c;
        else if (c < 2048) { clean[used++] = 0xc0 | (c >> 6); clean[used++] = 0x80 | (c & 63); }
        else { clean[used++] = 0xe0 | (c >> 12); clean[used++] = 0x80 | ((c >> 6) & 63); clean[used++] = 0x80 | (c & 63); }
    }
    clean[used] = 0;
    return !strcmp(clean, "确认发送") || !strcmp(clean, "确认发送邮件");
}

static cJSON *handle_mail(const cJSON *request)
{
    char *state_text = xiaozhi_chat_state_json();
    cJSON *state = state_text ? cJSON_Parse(state_text) : NULL;
    free(state_text);
    const cJSON *turn_value = cJSON_GetObjectItemCaseSensitive(state, "turn");
    unsigned turn = cJSON_IsNumber(turn_value) ? (unsigned)turn_value->valuedouble : 0;
    const char *action = field(request, "action");
    const char *id = field(request, "draft_id"), *digest = field(request, "digest");
    const cJSON *rev = cJSON_GetObjectItemCaseSensitive(request, "revision");
    bool identity = hex_id(id, 16, 64) && hex_id(digest, 64, 64) && cJSON_IsNumber(rev) &&
        isfinite(rev->valuedouble) && rev->valuedouble >= 1 && rev->valuedouble <= 1000000 && rev->valuedouble == rev->valueint;
    cJSON *reply = cJSON_CreateObject();
    if (!reply) { cJSON_Delete(state); return NULL; }
    const char *error = NULL;
    xSemaphoreTake(s_mail_lock, portMAX_DELAY);
    bool same = identity && !strcmp(id, s_mail.id) && rev->valueint == (int)s_mail.revision && !strcmp(digest, s_mail.digest);
    if (!strcmp(action, "show")) {
        const char *text = field(request, "text");
        if (!identity || !*text || strlen(text) > 5600 || !chat_utf8_valid(text) || !state || !turn_value)
            error = "Invalid draft text/identity or chat service not ready";
        else if (same && s_mail.active && esp_timer_get_time() - s_mail.displayed_at <= 600000000) { /* Idempotent preview retry. */ }
        else if (!same && s_mail.active && !strcmp(id, s_mail.id) && rev->valueint <= (int)s_mail.revision)
            error = "Draft revision conflict";
        else {
            uint32_t generation;
            if (tft_demo_overlay("邮件草稿", text, &generation) != ESP_OK) error = "TFT draft view unavailable";
            else {
                memset(&s_mail, 0, sizeof(s_mail));
                snprintf(s_mail.id, sizeof(s_mail.id), "%s", id);
                snprintf(s_mail.digest, sizeof(s_mail.digest), "%s", digest);
                s_mail.revision = rev->valueint; s_mail.display_turn = turn;
                s_mail.displayed_at = esp_timer_get_time(); s_mail.generation = generation; s_mail.active = true;
            }
        }
    } else if (!strcmp(action, "claim")) {
        if (!same || !s_mail.active || strcmp(field(request, "boot_id"), s_boot)) error = "Draft or board boot changed; show the draft again";
        else if (!tft_demo_overlay_presented(s_mail.generation)) error = "Draft has not reached the TFT yet";
        else if (!state || turn <= s_mail.display_turn || !confirmation(field(state, "recognized_question")))
            error = "请先查看草稿，再单独说：确认发送";
        else if (esp_timer_get_time() - s_mail.displayed_at > 600000000)
            error = "Draft preview expired; show it again and confirm";
        else if (s_mail.claimed && turn != s_mail.claimed_turn)
            error = "This draft already has a send attempt; edit or show a new revision";
        else { s_mail.claimed = true; s_mail.claimed_turn = turn; }
    } else if (!strcmp(action, "clear") || !strcmp(action, "result")) {
        if (!same) error = "Draft changed";
        else {
            s_mail.active = false;
            tft_demo_overlay_clear();
            tft_demo_show_text("邮件状态", !strcmp(action, "clear") ? "邮件草稿已取消。" : field(request, "message"));
        }
    } else if (strcmp(action, "status")) error = "Unknown mail action";
    cJSON_AddBoolToObject(reply, "ok", error == NULL);
    if (error) cJSON_AddStringToObject(reply, "error", error);
    cJSON_AddStringToObject(reply, "device_id", s_mac);
    cJSON_AddStringToObject(reply, "boot_id", s_boot);
    cJSON_AddStringToObject(reply, "firmware", APP_FIRMWARE_VERSION);
    cJSON_AddBoolToObject(reply, "camera_attachment_available", true);
    cJSON_AddStringToObject(reply, "draft_id", s_mail.id);
    cJSON_AddStringToObject(reply, "digest", s_mail.digest);
    cJSON_AddNumberToObject(reply, "revision", s_mail.revision);
    cJSON_AddBoolToObject(reply, "active", s_mail.active);
    cJSON_AddBoolToObject(reply, "displayed", s_mail.active && tft_demo_overlay_presented(s_mail.generation));
    cJSON_AddNumberToObject(reply, "display_turn", s_mail.display_turn);
    cJSON_AddBoolToObject(reply, "claimed", s_mail.claimed);
    cJSON_AddNumberToObject(reply, "confirmation_turn", s_mail.claimed_turn);
    xSemaphoreGive(s_mail_lock);
    cJSON_Delete(state);
    return reply;
}

esp_err_t mail_bridge_handler(httpd_req_t *req)
{
    char auth[96];
    if (!s_mail_lock || httpd_req_get_hdr_value_str(req, "Authorization", auth, sizeof(auth)) != ESP_OK ||
        strcmp(auth, "Bearer " MAIL_BRIDGE_KEY)) {
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_hdr(req, "Connection", "close"); httpd_resp_sendstr(req, "{}"); return ESP_FAIL;
    }
    if (!req->content_len || req->content_len >= 6144) {
        httpd_resp_set_status(req, "413 Content Too Large");
        httpd_resp_set_hdr(req, "Connection", "close"); httpd_resp_sendstr(req, "{}"); return ESP_FAIL;
    }
    char *body = malloc(req->content_len + 1);
    if (!body) return ESP_ERR_NO_MEM;
    size_t used = 0;
    while (used < req->content_len) {
        int n = httpd_req_recv(req, body + used, req->content_len - used);
        if (n <= 0) { free(body); return ESP_FAIL; }
        used += n;
    }
    body[used] = 0;
    cJSON *request = !memchr(body, 0, used) && chat_utf8_valid(body) ? cJSON_ParseWithOpts(body, NULL, true) : NULL;
    free(body);
    const char *action = field(request, "action");
    if (cJSON_IsObject(request) && (!strcmp(action, "photo_start") ||
        !strcmp(action, "photo_fetch") || !strcmp(action, "photo_cancel"))) {
        esp_err_t error = handle_photo(req, request);
        cJSON_Delete(request);
        return error;
    }
    cJSON *reply = cJSON_IsObject(request) ? handle_mail(request) : NULL;
    cJSON_Delete(request);
    if (!reply) { httpd_resp_set_status(req, "400 Bad Request"); return httpd_resp_sendstr(req, "{}"); }
    char *json = cJSON_PrintUnformatted(reply); cJSON_Delete(reply);
    if (!json) return ESP_ERR_NO_MEM;
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, json); free(json); return err;
}

esp_err_t mail_bridge_init(void)
{
    s_mail_lock = xSemaphoreCreateMutex();
    if (!s_mail_lock) return ESP_ERR_NO_MEM;
    uint8_t mac[6]; esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_mac, sizeof(s_mac), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0],mac[1],mac[2],mac[3],mac[4],mac[5]);
    snprintf(s_boot, sizeof(s_boot), "%08lx%08lx%08lx%08lx", (unsigned long)esp_random(), (unsigned long)esp_random(), (unsigned long)esp_random(), (unsigned long)esp_random());
    return ESP_OK;
}

void mail_bridge_poll(void)
{
    static int64_t next_bind;
    int64_t now = esp_timer_get_time();
    if (!s_mail_lock || !esp_netif_get_handle_from_ifkey("WIFI_STA_DEF")) return;
    if (s_udp < 0 && now >= next_bind) {
        next_bind = now + 10000000;
        s_udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons(DISCOVERY_PORT), .sin_addr.s_addr = htonl(INADDR_ANY)};
        if (s_udp >= 0 && bind(s_udp, (struct sockaddr *)&address, sizeof(address)) < 0) { close(s_udp); s_udp = -1; }
    }
    if (s_udp < 0) return;
    for (unsigned i = 0; i < 4; ++i) {
        char query[48]; struct sockaddr_in peer; socklen_t length = sizeof(peer);
        int n = recvfrom(s_udp, query, sizeof(query)-1, MSG_DONTWAIT, (struct sockaddr *)&peer, &length);
        if (n < 0) break;
        query[n] = 0;
        if (strcmp(query, "XZMAIL_DISCOVER_V1")) continue;
        char reply[200];
        int bytes = snprintf(reply, sizeof(reply), "{\"service\":\"xiaozhi-mail-v1\",\"device_id\":\"%s\",\"port\":80,\"firmware\":\"%s\"}", s_mac, APP_FIRMWARE_VERSION);
        sendto(s_udp, reply, bytes, MSG_DONTWAIT, (struct sockaddr *)&peer, length);
    }
}

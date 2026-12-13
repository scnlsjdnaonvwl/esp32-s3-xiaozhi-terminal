#pragma once
#include <stdbool.h>
#include "esp_err.h"
#include "cJSON.h"
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *data;
    size_t bytes;
    unsigned width, height, format;
} camera_snapshot_t;
/* Called by the existing chat worker. Temporarily negotiate native resolution,
 * restore preview, return an owned PSRAM frame. Caller frees data after upload.
 * No file/NVS/Flash writes. Timeout/cancel results are freed by camera_task. */
esp_err_t camera_snapshot_capture(camera_snapshot_t *image, unsigned timeout_ms);

/* Non-blocking LAN attachment requests share the same single capture slot.
 * A matching request ID owns the result. Poll transfers ownership only when
 * ready; the caller then frees image.data. Uncollected results expire. */
esp_err_t camera_snapshot_begin(uint32_t *request_id, unsigned timeout_ms);
esp_err_t camera_snapshot_poll(uint32_t request_id, camera_snapshot_t *image, bool *ready);
esp_err_t camera_snapshot_cancel(uint32_t request_id);

/* Compact snapshot for device tools; no frames or USB descriptor arrays. */
typedef struct {
    bool initialized, powered, enabled, vbus_enabled, stream_open, live, power_fault;
    esp_err_t last_error;
    char phase[24], hint[256];
} camera_preview_status_t;

esp_err_t camera_preview_init(void);
void camera_preview_power(bool carrier_present);
esp_err_t camera_preview_action(const char *action);
bool camera_preview_live(void);
void camera_preview_get_status(camera_preview_status_t *state);
void camera_preview_add_state(cJSON *root);

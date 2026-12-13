#pragma once
#include "camera_preview.h"

/* Preserve native dimensions. MJPEG is reused; YUY2 is encoded at quality 90.
 * On success the owned PSRAM payload is JPEG. Caller frees it on every path. */
esp_err_t camera_snapshot_encode_jpeg(camera_snapshot_t *image);

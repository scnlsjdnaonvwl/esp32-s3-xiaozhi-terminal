#include "camera_jpeg.h"
#include "camera_pixels.h"
#include "camera_snapshot_plan.h"
#include "esp_heap_caps.h"
#include "esp_jpeg_enc.h"
#include <stdlib.h>

esp_err_t camera_snapshot_encode_jpeg(camera_snapshot_t *image)
{
    if (!image || !image->data || !image->width || !image->height ||
        !image->bytes || image->bytes > CAMERA_SNAPSHOT_MAX_BYTES) return ESP_ERR_INVALID_ARG;
    unsigned w, h;
    if (image->format == CAMERA_FORMAT_MJPEG) {
        return camera_jpeg_full_dimensions(image->data, image->bytes, &w, &h) &&
            w == image->width && h == image->height ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }
    if (image->format != CAMERA_FORMAT_YUY2 ||
        image->bytes != (size_t)image->width * image->height * 2) return ESP_ERR_NOT_SUPPORTED;
    size_t capacity = (size_t)image->width * image->height * 3 + 8192;
    if (capacity > CAMERA_SNAPSHOT_MAX_BYTES) capacity = CAMERA_SNAPSHOT_MAX_BYTES;
    uint8_t *jpeg = heap_caps_aligned_alloc(16, capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!jpeg) return ESP_ERR_NO_MEM;
    jpeg_enc_config_t config = DEFAULT_JPEG_ENC_CONFIG();
    config.width = image->width; config.height = image->height;
    config.src_type = JPEG_PIXEL_FORMAT_YCbYCr;
    config.subsampling = JPEG_SUBSAMPLE_422;
    config.quality = 90; config.rotate = JPEG_ROTATE_0D; config.task_enable = false;
    jpeg_enc_handle_t encoder = NULL;
    jpeg_error_t result = jpeg_enc_open(&config, &encoder);
    int bytes = 0;
    if (result == JPEG_ERR_OK)
        result = jpeg_enc_process(encoder, image->data, image->bytes, jpeg, capacity, &bytes);
    if (encoder) jpeg_enc_close(encoder);
    if (result != JPEG_ERR_OK || bytes <= 0 || (size_t)bytes > capacity ||
        !camera_jpeg_full_dimensions(jpeg, bytes, &w, &h) || w != image->width || h != image->height) {
        free(jpeg); return result == JPEG_ERR_NO_MEM ? ESP_ERR_NO_MEM : ESP_FAIL;
    }
    free(image->data); image->data = jpeg; image->bytes = bytes; image->format = CAMERA_FORMAT_MJPEG;
    return ESP_OK;
}

#include "camera_preview.h"
#include "camera_pixels.h"
#include "camera_snapshot_plan.h"
#include "tft_demo.h"
#include "chat_text.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sdkconfig.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "jpeg_decoder.h"
#include "usb/usb_host.h"
#include "usb/uvc_host.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define MAX_MODES 64
#define JPEG_BUFFER_BYTES (192 * 1024)
#define JPEG_WORK_BYTES 8192
#define USB_ENABLE GPIO_NUM_21
#define USB_FAULT GPIO_NUM_47

typedef struct {
    unsigned format, width, height;
    uint32_t interval;
    uint64_t score;
} camera_mode_t;

typedef struct {
    char stage[48];
    esp_err_t error;
    size_t requested_bytes;
    uint32_t requested_caps;
    size_t free_internal, largest_internal, free_dma, largest_dma, free_psram, largest_psram;
} camera_failure_t;

static const char *TAG = "CAMERA";
static SemaphoreHandle_t s_lock;
static QueueHandle_t s_frames;
static struct {
    bool initialized, powered, wanted, restart, fatal, fault_latched;
    bool vbus, usb_present, uvc_ready, accept_frames, streaming, disconnected;
    uint8_t address, probe_address, uvc_address, stream_index;
    uint16_t vid, pid, endpoint_mps;
    unsigned device_revision, received, rendered, skipped, decode_errors;
    unsigned transfer_errors, overflows, underflows, disconnects, faults, attempts, stack_free;
    unsigned width, height, format, mode_count, reported_modes;
    unsigned rotation;
    uvc_host_frame_info_t *profiles;
    float source_fps, receive_fps, preview_fps;
    int64_t next_frame_at, last_frame_at;
    camera_mode_t modes[MAX_MODES];
    esp_err_t last_error;
    char phase[24], hint[256], speed[24];
    char init_stage[48];
    camera_failure_t failure;
} s;

/* Only camera_task owns these resources. Callbacks just update state/queue. */
static bool s_usb_installed, s_daemon_started, s_uvc_installed;
static usb_host_client_handle_t s_observer;
static usb_device_handle_t s_probe;
static uvc_host_stream_hdl_t s_stream;
static uint16_t *s_image, *s_decoded;
static void *s_jpeg_work;
static camera_mode_t s_candidates[MAX_MODES];
static unsigned s_candidate_count, s_candidate_position, s_loaded_revision;
static camera_mode_t s_active_mode;
/* One capture owner at a time (chat or LAN), resource owner camera_task. */
static uint32_t s_photo_serial;
static struct {
    bool pending, processing, done, cancel, abandoned;
    uint32_t request_id;
    int64_t deadline;
    esp_err_t error;
    camera_snapshot_t image;
} s_photo;

/* Save the heap at the failing call, before cleanup changes the available memory.
   Driver calls allocate several objects, so their requested_bytes is deliberately 0. */
static esp_err_t record_step(const char *stage, size_t bytes, uint32_t caps, esp_err_t err)
{
    camera_failure_t failure = {0};
    if (err != ESP_OK) {
        chat_text_copy(failure.stage, sizeof(failure.stage), stage);
        failure.error = err; failure.requested_bytes = bytes; failure.requested_caps = caps;
        failure.free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        failure.largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        failure.free_dma = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        failure.largest_dma = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        failure.free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        failure.largest_psram = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    chat_text_copy(s.init_stage, sizeof(s.init_stage), stage);
    if (err != ESP_OK) s.failure = failure;
    xSemaphoreGive(s_lock);
    return err;
}

static void status(const char *phase, const char *hint, esp_err_t err)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool changed = strcmp(s.phase, phase) || strcmp(s.hint, hint);
    chat_text_copy(s.phase, sizeof(s.phase), phase);
    chat_text_copy(s.hint, sizeof(s.hint), hint);
    s.last_error = err;
    xSemaphoreGive(s_lock);
    if (changed) {
        tft_demo_video_hint(hint);
        ESP_LOGI(TAG, "%s: %s", phase, esp_err_to_name(err));
    }
}

static void observer_event(const usb_host_client_event_msg_t *event, void *argument)
{
    (void)argument;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (event->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        s.address = s.probe_address = event->new_dev.address;
        s.usb_present = true;
    } else if (event->event == USB_HOST_CLIENT_EVENT_DEV_GONE ||
               (event->event == USB_HOST_CLIENT_EVENT_DEV_REMOVED && event->dev_removed.address == s.address)) {
        s.usb_present = s.uvc_ready = false;
        s.disconnected = true;
    }
    xSemaphoreGive(s_lock);
}

static void driver_event(const uvc_host_driver_event_data_t *event, void *argument)
{
    (void)argument;
    if (event->type != UVC_HOST_DRIVER_EVENT_DEVICE_CONNECTED) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* This carrier accepts a single camera directly, using its first UVC function. */
    if (!s.uvc_ready || event->device_connected.uvc_stream_index == 0) {
        s.uvc_address = event->device_connected.dev_addr;
        s.stream_index = event->device_connected.uvc_stream_index;
        s.uvc_ready = true;
        ++s.device_revision;
    }
    xSemaphoreGive(s_lock);
}

static void stream_event(const uvc_host_stream_event_data_t *event, void *argument)
{
    (void)argument;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    switch (event->type) {
    case UVC_HOST_DEVICE_DISCONNECTED:
        s.disconnected = true; s.uvc_ready = s.usb_present = false;
        break;
    case UVC_HOST_TRANSFER_ERROR:
        ++s.transfer_errors; s.last_error = event->transfer_error.error;
        break;
    case UVC_HOST_FRAME_BUFFER_OVERFLOW: ++s.overflows; break;
    case UVC_HOST_FRAME_BUFFER_UNDERFLOW: ++s.underflows; break;
    default: break;
    }
    xSemaphoreGive(s_lock);
}

static bool frame_received(const uvc_host_frame_t *frame, void *argument)
{
    (void)argument;
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ++s.received;
    if ((!s.wanted && !s_photo.pending) || !s.powered || !s.vbus || !s.accept_frames || s.fault_latched ||
        (!s_photo.pending && s.source_fps > CONFIG_APP_CAMERA_PREVIEW_FPS + 0.5f && now < s.next_frame_at) ||
        !frame->data || !frame->data_len ||
        frame->data_len > frame->data_buffer_len) {
        ++s.skipped; xSemaphoreGive(s_lock); return true;
    }
    bool queued = xQueueSend(s_frames, &frame, 0) == pdTRUE;
    if (queued) s.next_frame_at = now + 1000000 / CONFIG_APP_CAMERA_PREVIEW_FPS;
    else ++s.skipped;
    xSemaphoreGive(s_lock);
    /* Retain only queued frames. They are returned exactly once by camera_task. */
    return !queued;
}

static void host_daemon(void *argument)
{
    (void)argument;
    for (;;) {
        uint32_t flags = 0;
        esp_err_t err = usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (err != ESP_OK) vTaskDelay(pdMS_TO_TICKS(20));
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) usb_host_device_free_all();
    }
}

static esp_err_t install_host(void)
{
    esp_err_t err;
    if (!s_usb_installed) {
        /* Permit levels 1..3; a level-1-only request can fail while RAM remains plentiful. */
        const usb_host_config_t config = {.skip_phy_setup = false, .intr_flags = ESP_INTR_FLAG_LOWMED};
        err = record_step("usb_host_install", 0, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA, usb_host_install(&config));
        if (err != ESP_OK) return err;
        s_usb_installed = true;
    }
    if (!s_daemon_started) {
        err = record_step("usb_daemon_task", 4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT,
            xTaskCreatePinnedToCore(host_daemon, "usb_host_daemon", 4096, NULL, 6, NULL, 1) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
        if (err != ESP_OK) return err;
        s_daemon_started = true;
    }
    if (!s_observer) {
        const usb_host_client_config_t config = {.is_synchronous = false, .max_num_event_msg = 10,
            .flags.notify_dev_removed = true,
            .async = {.client_event_callback = observer_event, .callback_arg = NULL}};
        err = record_step("usb_observer", 0, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT,
            usb_host_client_register(&config, &s_observer));
        if (err != ESP_OK) return err;
    }
    if (!s_uvc_installed) {
        const uvc_host_driver_config_t config = {.driver_task_stack_size = 6144,
            .driver_task_priority = 5, .xCoreID = 1, .create_background_task = true,
            .event_cb = driver_event, .user_ctx = NULL};
        err = record_step("uvc_driver_install", 0, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT, uvc_host_install(&config));
        if (err != ESP_OK) return err;
        s_uvc_installed = true;
    }
    return ESP_OK;
}

static void inspect_device(uint8_t address)
{
    if (s_probe) { usb_host_device_close(s_observer, s_probe); s_probe = NULL; }
    esp_err_t err = usb_host_device_open(s_observer, address, &s_probe);
    if (err != ESP_OK) return;
    const usb_device_desc_t *desc = NULL;
    const usb_config_desc_t *config = NULL;
    usb_device_info_t info = {0};
    usb_host_get_device_descriptor(s_probe, &desc);
    usb_host_get_active_config_descriptor(s_probe, &config);
    usb_host_device_info(s_probe, &info);
    unsigned max_packet = 0;
    if (config && config->wTotalLength <= 4096) {
        const uint8_t *bytes = (const uint8_t *)config;
        for (size_t i = 0; i + 2 <= config->wTotalLength;) {
            unsigned length = bytes[i];
            if (length < 2 || length > config->wTotalLength - i) break;
            if (bytes[i+1] == 5 && length >= 7 && (bytes[i+2] & 0x80)) {
                unsigned mps = (((unsigned)bytes[i+5] << 8) | bytes[i+4]) & 0x7ff;
                if (mps > max_packet) max_packet = mps;
            }
            i += length;
        }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (desc) { s.vid = desc->idVendor; s.pid = desc->idProduct; }
    s.endpoint_mps = max_packet;
    chat_text_copy(s.speed, sizeof(s.speed), info.speed == USB_SPEED_FULL ? "Full-Speed 12Mbps" : "Other USB speed");
    xSemaphoreGive(s_lock);
}

static esp_err_t close_stream(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY); s.accept_frames = s.streaming = false; xSemaphoreGive(s_lock);
    if (!s_stream) return ESP_OK;
    uvc_host_stream_stop(s_stream);
    const uvc_host_frame_t *frame;
    while (xQueueReceive(s_frames, &frame, 0) == pdTRUE)
        uvc_host_frame_return(s_stream, (uvc_host_frame_t *)frame);
    esp_err_t err = uvc_host_stream_close(s_stream);
    if (err == ESP_OK) s_stream = NULL;
    return err;
}

static esp_err_t allocate_images(void)
{
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    const size_t image_bytes = TFT_WIDTH * TFT_HEIGHT * sizeof(uint16_t);
    if (!s_image) s_image = heap_caps_malloc(image_bytes, caps);
    esp_err_t err = record_step("image_buffer", image_bytes, caps, s_image ? ESP_OK : ESP_ERR_NO_MEM);
    if (err != ESP_OK) return err;
    return record_step("tft_video_buffer", image_bytes, caps, tft_demo_video_enable(true));
}

static esp_err_t prepare_decoder(unsigned format)
{
    if (format != CAMERA_FORMAT_MJPEG) {
        free(s_decoded); s_decoded = NULL;
        free(s_jpeg_work); s_jpeg_work = NULL;
        return ESP_OK;
    }
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    if (!s_decoded) s_decoded = heap_caps_malloc(JPEG_BUFFER_BYTES, caps);
    esp_err_t err = record_step("jpeg_output", JPEG_BUFFER_BYTES, caps, s_decoded ? ESP_OK : ESP_ERR_NO_MEM);
    if (err != ESP_OK) return err;
    /* TJpgDec accesses this CPU workspace through ordinary pointers, without DMA. */
    if (!s_jpeg_work) s_jpeg_work = heap_caps_malloc(JPEG_WORK_BYTES, caps);
    err = record_step("jpeg_work", JPEG_WORK_BYTES, caps, s_jpeg_work ? ESP_OK : ESP_ERR_NO_MEM);
    if (err != ESP_OK) return err;
    return ESP_OK;
}

static void free_images(void)
{
    free(s_image); free(s_decoded); free(s_jpeg_work);
    s_image = s_decoded = NULL; s_jpeg_work = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    free(s.profiles); s.profiles = NULL;
    s.mode_count = s.reported_modes = 0;
    xSemaphoreGive(s_lock);
}

static esp_err_t load_modes(uint8_t address, uint8_t index)
{
    size_t count = 0;
    esp_err_t err = uvc_host_get_frame_list(address, index, NULL, &count);
    if (err != ESP_OK || !count || count > 128) return err != ESP_OK ? err : ESP_ERR_NOT_SUPPORTED;
    uvc_host_frame_info_t *list = heap_caps_malloc(count * sizeof(*list), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!list) return record_step("uvc_mode_list", count * sizeof(*list),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, ESP_ERR_NO_MEM);
    err = uvc_host_get_frame_list(address, index, (uvc_host_frame_info_t (*)[])list, &count);
    s_candidate_count = s_candidate_position = 0;
    if (err == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        free(s.profiles); s.profiles = list;
        s.mode_count = count; s.reported_modes = 0;
        for (size_t i = 0; i < count; ++i) {
            uvc_host_frame_info_t *info = list + i;
            size_t intervals = info->interval_type;
            if (intervals > CONFIG_UVC_INTERVAL_ARRAY_SIZE) intervals = CONFIG_UVC_INTERVAL_ARRAY_SIZE;
            camera_mode_t mode = {.format = info->format == UVC_VS_FORMAT_MJPEG ? CAMERA_FORMAT_MJPEG :
                info->format == UVC_VS_FORMAT_YUY2 ? CAMERA_FORMAT_YUY2 : 0,
                .width = info->h_res, .height = info->v_res};
            uint32_t rates[CONFIG_UVC_INTERVAL_ARRAY_SIZE];
            size_t rate_count = camera_collect_intervals(mode.format, mode.width, mode.height,
                info->default_interval, intervals ? info->interval : NULL,
                intervals, intervals ? 0 : info->interval_min, intervals ? 0 : info->interval_max,
                intervals ? 0 : info->interval_step, CONFIG_APP_CAMERA_PREVIEW_FPS,
                rates, CONFIG_UVC_INTERVAL_ARRAY_SIZE);
            mode.interval = rate_count ? rates[0] : info->default_interval;
            mode.score = camera_mode_score(mode.format, mode.width, mode.height, mode.interval);
            if (s.reported_modes < MAX_MODES) s.modes[s.reported_modes++] = mode;
            for (size_t r = 0; r < rate_count && s_candidate_count < MAX_MODES; ++r) {
                mode.interval = rates[r];
                mode.score = camera_mode_score(mode.format, mode.width, mode.height, mode.interval);
                s_candidates[s_candidate_count++] = mode;
            }
        }
        xSemaphoreGive(s_lock);
        list = NULL; /* Raw rate descriptors remain in PSRAM for webpage diagnostics. */
        for (unsigned i = 1; i < s_candidate_count; ++i) {
            camera_mode_t mode = s_candidates[i]; unsigned j = i;
            while (j && (s_candidates[j-1].score > mode.score ||
                (s_candidates[j-1].score == mode.score && s_candidates[j-1].interval > mode.interval))) {
                s_candidates[j] = s_candidates[j-1]; --j;
            }
            s_candidates[j] = mode;
        }
        if (!s_candidate_count) err = ESP_ERR_NOT_SUPPORTED;
    }
    free(list);
    return err;
}

static esp_err_t open_mode(uint8_t address, uint8_t index, camera_mode_t mode, bool snapshot)
{
    char hint[256];
    snprintf(hint, sizeof(hint), "正在尝试 %s %u×%u，%.1f 帧/秒。\n\n手机网页可查看摄像头识别信息。",
        mode.format == CAMERA_FORMAT_MJPEG ? "MJPEG" : "YUY2", mode.width, mode.height, 10000000.0 / mode.interval);
    status("negotiating", hint, ESP_OK);
    esp_err_t err = snapshot ? ESP_OK : prepare_decoder(mode.format);
    if (err != ESP_OK) return err;
    size_t photo_bytes = (size_t)mode.width * mode.height * 3 + 8192;
    if (photo_bytes > CAMERA_SNAPSHOT_MAX_BYTES) photo_bytes = CAMERA_SNAPSHOT_MAX_BYTES;
    const uvc_host_stream_config_t config = {
        .event_cb = stream_event, .frame_cb = frame_received,
        .usb = {.dev_addr = address, .vid = 0, .pid = 0, .uvc_stream_index = index},
        .vs_format = {.h_res = mode.width, .v_res = mode.height, .fps = 10000000.0f / mode.interval,
            .format = mode.format == CAMERA_FORMAT_MJPEG ? UVC_VS_FORMAT_MJPEG : UVC_VS_FORMAT_YUY2},
        .advanced = {.number_of_frame_buffers = 2,
            .frame_size = mode.format == CAMERA_FORMAT_MJPEG ?
                (snapshot ? photo_bytes : JPEG_BUFFER_BYTES) : mode.width * mode.height * 2,
            .frame_heap_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
            .number_of_urbs = 3, .urb_size = 0},
    };
    xSemaphoreTake(s_lock, portMAX_DELAY); ++s.attempts; xSemaphoreGive(s_lock);
    err = record_step("uvc_stream_open", 0, 0,
        uvc_host_stream_open(&config, pdMS_TO_TICKS(1000), &s_stream));
    if (err != ESP_OK) return err;
    xSemaphoreTake(s_lock, portMAX_DELAY); s.accept_frames = true; s.next_frame_at = 0; xSemaphoreGive(s_lock);
    err = record_step("uvc_stream_start", 0, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA,
        uvc_host_stream_start(s_stream));
    if (err != ESP_OK) { close_stream(); return err; }
    uvc_host_stream_format_t actual = {0};
    err = uvc_host_stream_format_get(s_stream, &actual);
    if (err != ESP_OK) { close_stream(); return err; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.streaming = true; s.width = actual.h_res; s.height = actual.v_res;
    s.format = mode.format; s.source_fps = actual.fps;
    s_active_mode = mode;
    s_active_mode.width = actual.h_res; s_active_mode.height = actual.v_res;
    if (actual.fps > 0) s_active_mode.interval = (uint32_t)(10000000.0f / actual.fps + 0.5f);
    xSemaphoreGive(s_lock);
    status("receiving", "UVC 流已打开，正在等待第一帧。\n\nSW9 或网页可关闭摄像头。", ESP_OK);
    return ESP_OK;
}

static esp_err_t open_next_mode(uint8_t address, uint8_t index)
{
    if (s_candidate_position >= s_candidate_count) return ESP_ERR_NOT_SUPPORTED;
    return open_mode(address, index, s_candidates[s_candidate_position++], false);
}

static void finish_photo(esp_err_t error, camera_snapshot_t *image)
{
    uint8_t *discard = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_photo.pending = s_photo.processing = false;
    if (s_photo.abandoned) {
        if (image) discard = image->data;
        memset(&s_photo, 0, sizeof(s_photo));
    } else {
        s_photo.error = error;
        if (image) s_photo.image = *image;
        s_photo.done = true;
    }
    xSemaphoreGive(s_lock);
    free(discard);
}

static bool photo_alive(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool alive = s_photo.pending && !s_photo.cancel && s.powered && s.uvc_ready &&
                 !s.fault_latched && esp_timer_get_time() < s_photo.deadline;
    xSemaphoreGive(s_lock);
    if (!gpio_get_level(USB_FAULT)) {
        gpio_set_level(USB_ENABLE, 0);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s.fault_latched = true; s.vbus = false; ++s.faults;
        xSemaphoreGive(s_lock);
        return false;
    }
    return alive;
}

/* Only camera_task changes USB streams. Native frames are copied before return;
 * TFT crop/rotation/colour conversion never participates in the uploaded image. */
static void capture_on_camera_task(uint8_t address, uint8_t index)
{
    bool had_preview = s_stream != NULL;
    camera_mode_t previous = s_active_mode;
    camera_snapshot_t image = {0};
    esp_err_t error = close_stream();
    size_t count = s.mode_count, used = 0;
    camera_mode_t *modes = count ? heap_caps_calloc(count, sizeof(*modes),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
    if (error != ESP_OK) goto restore_preview;
    if (!modes) { error = ESP_ERR_NO_MEM; goto restore_preview; }
    for (size_t i = 0; i < count; ++i) {
        const uvc_host_frame_info_t *info = s.profiles + i;
        camera_mode_t mode = {.format = info->format == UVC_VS_FORMAT_MJPEG ? CAMERA_FORMAT_MJPEG :
            info->format == UVC_VS_FORMAT_YUY2 ? CAMERA_FORMAT_YUY2 : 0,
            .width = info->h_res, .height = info->v_res};
        size_t intervals = info->interval_type;
        if (intervals > CONFIG_UVC_INTERVAL_ARRAY_SIZE) intervals = CONFIG_UVC_INTERVAL_ARRAY_SIZE;
        mode.interval = camera_select_interval(info->default_interval, intervals ? info->interval : NULL,
            intervals, intervals ? 0 : info->interval_min, intervals ? 0 : info->interval_max,
            intervals ? 0 : info->interval_step, 1);
        mode.score = camera_snapshot_score(mode.format, mode.width, mode.height, mode.interval);
        if (mode.score != UINT64_MAX) modes[used++] = mode;
    }
    for (size_t i = 1; i < used; ++i) {
        camera_mode_t mode = modes[i]; size_t j = i;
        while (j && modes[j-1].score > mode.score) { modes[j] = modes[j-1]; --j; }
        modes[j] = mode;
    }
    error = ESP_ERR_NOT_SUPPORTED;
    /* Bounded wait: try three highest native modes, then the known preview mode
     * (or the smallest safe native candidate when preview was off). */
    for (size_t attempt = 0; attempt < 4 && photo_alive(); ++attempt) {
        camera_mode_t mode;
        if (attempt < 3 && attempt < used) mode = modes[attempt];
        else if (had_preview) mode = previous;
        else if (used) mode = modes[used - 1];
        else break;
        status("snapshot", "正在获取原始分辨率图像，完成后恢复预览。", ESP_OK);
        error = open_mode(address, index, mode, true);
        if (error != ESP_OK) continue;
        unsigned warmup = 0;
        int64_t stop_at = esp_timer_get_time() + 4500000;
        while (photo_alive() && esp_timer_get_time() < stop_at) {
            if (s_observer) usb_host_client_handle_events(s_observer, pdMS_TO_TICKS(20));
            const uvc_host_frame_t *frame;
            if (xQueueReceive(s_frames, &frame, pdMS_TO_TICKS(20)) != pdTRUE) continue;
            unsigned w = frame->vs_format.h_res, h = frame->vs_format.v_res;
            size_t bytes = frame->data_len;
            bool valid = frame->data && bytes && bytes <= frame->data_buffer_len &&
                         bytes <= CAMERA_SNAPSHOT_MAX_BYTES;
            if (valid && mode.format == CAMERA_FORMAT_MJPEG) {
                valid = camera_jpeg_full_dimensions(frame->data, bytes, &w, &h);
                /* Remove trailing transport padding, require a complete JPEG. */
                size_t end = bytes;
                while (valid && end > 2 && !(frame->data[end-2] == 0xff && frame->data[end-1] == 0xd9)) --end;
                valid = valid && end > 2;
                bytes = end;
            } else if (valid) {
                bytes = (size_t)w * h * 2;
                valid = !(w & 7) && !(h & 7) && bytes <= frame->data_len && bytes <= CAMERA_SNAPSHOT_MAX_BYTES;
            }
            valid = valid && w == mode.width && h == mode.height;
            if (valid && warmup++) {
                image.data = heap_caps_aligned_alloc(16, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (image.data) {
                    memcpy(image.data, frame->data, bytes);
                    image.bytes = bytes; image.width = w; image.height = h; image.format = mode.format;
                    error = ESP_OK;
                } else error = ESP_ERR_NO_MEM;
            }
            uvc_host_frame_return(s_stream, (uvc_host_frame_t *)frame);
            if (image.data || error == ESP_ERR_NO_MEM) break;
        }
        esp_err_t close_error = close_stream();
        if (close_error != ESP_OK) {
            free(image.data); memset(&image, 0, sizeof(image)); error = close_error; break;
        }
        if (image.data) break;
        if (error != ESP_ERR_NO_MEM) error = ESP_ERR_TIMEOUT;
    }
restore_preview:
    free(modes);
    if (!photo_alive()) { free(image.data); memset(&image, 0, sizeof(image)); error = ESP_ERR_INVALID_STATE; }
    xSemaphoreTake(s_lock, portMAX_DELAY); bool preview = s.wanted && s.powered && !s.fault_latched; xSemaphoreGive(s_lock);
    if (s_stream) {
        xSemaphoreTake(s_lock, portMAX_DELAY); s.fatal = true; xSemaphoreGive(s_lock);
        free(image.data); memset(&image, 0, sizeof(image));
    } else if (preview) {
        /* Restore the exact previously negotiated preview, leaving its normal
         * candidate fallback loop available if restoration itself fails. */
        esp_err_t restore = had_preview ? open_mode(address, index, previous, false) : ESP_ERR_NOT_SUPPORTED;
        if (restore != ESP_OK) s_candidate_position = 0;
    }
    finish_photo(image.data ? ESP_OK : error, image.data ? &image : NULL);
}

static void expire_photo(void)
{
    uint8_t *discard = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_photo.done && esp_timer_get_time() >= s_photo.deadline + 8000000) {
        discard = s_photo.image.data;
        memset(&s_photo, 0, sizeof(s_photo));
    }
    xSemaphoreGive(s_lock);
    free(discard);
}

esp_err_t camera_snapshot_begin(uint32_t *request_id, unsigned timeout_ms)
{
    if (!request_id || !timeout_ms || timeout_ms > 30000) return ESP_ERR_INVALID_ARG;
    *request_id = 0;
    if (!s_lock || !s.initialized) return ESP_ERR_INVALID_STATE;
    expire_photo();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s.powered || s.fault_latched || s.fatal || s_photo.pending || s_photo.processing || s_photo.done) {
        xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE;
    }
    memset(&s_photo, 0, sizeof(s_photo));
    if (!++s_photo_serial) ++s_photo_serial;
    *request_id = s_photo.request_id = s_photo_serial;
    s_photo.pending = true; s_photo.deadline = esp_timer_get_time() + timeout_ms * 1000LL;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t camera_snapshot_poll(uint32_t request_id, camera_snapshot_t *image, bool *ready)
{
    if (!image || !ready || !request_id) return ESP_ERR_INVALID_ARG;
    memset(image, 0, sizeof(*image)); *ready = false;
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_photo.request_id != request_id || s_photo.abandoned) {
        xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE;
    }
    if (s_photo.done) {
        esp_err_t error = s_photo.error; *image = s_photo.image; *ready = true;
        memset(&s_photo, 0, sizeof(s_photo)); xSemaphoreGive(s_lock); return error;
    }
    if (esp_timer_get_time() >= s_photo.deadline) {
        s_photo.abandoned = s_photo.cancel = true;
        xSemaphoreGive(s_lock); return ESP_ERR_TIMEOUT;
    }
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t camera_snapshot_cancel(uint32_t request_id)
{
    if (!s_lock || !request_id) return ESP_ERR_INVALID_ARG;
    uint8_t *discard = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_photo.request_id != request_id) {
        xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE;
    }
    if (s_photo.done) {
        discard = s_photo.image.data;
        memset(&s_photo, 0, sizeof(s_photo));
    } else s_photo.abandoned = s_photo.cancel = true;
    xSemaphoreGive(s_lock);
    free(discard);
    return ESP_OK;
}

esp_err_t camera_snapshot_capture(camera_snapshot_t *image, unsigned timeout_ms)
{
    if (!image) return ESP_ERR_INVALID_ARG;
    memset(image, 0, sizeof(*image));
    uint32_t request_id;
    esp_err_t error = camera_snapshot_begin(&request_id, timeout_ms);
    if (error != ESP_OK) return error;
    for (;;) {
        bool ready;
        error = camera_snapshot_poll(request_id, image, &ready);
        if (error != ESP_OK || ready) return error;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static esp_err_t decode_frame(const uvc_host_frame_t *frame)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    unsigned rotation = s.rotation;
    xSemaphoreGive(s_lock);
    if (!frame->data || !frame->data_len || frame->data_len > frame->data_buffer_len) return ESP_ERR_INVALID_SIZE;
    if (frame->vs_format.format == UVC_VS_FORMAT_YUY2)
        return camera_yuy2_view(frame->data, frame->data_len, frame->vs_format.h_res, frame->vs_format.v_res,
            s_image, TFT_WIDTH, TFT_HEIGHT, rotation, true) ? ESP_OK : ESP_ERR_INVALID_SIZE;
    if (frame->vs_format.format != UVC_VS_FORMAT_MJPEG) return ESP_ERR_NOT_SUPPORTED;
    unsigned width, height;
    if (!camera_jpeg_dimensions(frame->data, frame->data_len, &width, &height)) return ESP_ERR_NOT_SUPPORTED;
    unsigned scale = 0;
    while (scale < 3 && ((width >> (scale+1)) >= TFT_WIDTH || (height >> (scale+1)) >= TFT_HEIGHT)) ++scale;
    esp_jpeg_image_cfg_t config = {.indata = frame->data, .indata_size = frame->data_len,
        .outbuf = (uint8_t *)s_decoded, .outbuf_size = JPEG_BUFFER_BYTES,
        .out_format = JPEG_IMAGE_FORMAT_RGB565, .out_scale = (esp_jpeg_image_scale_t)scale,
        .flags.swap_color_bytes = true,
        .advanced = {.working_buffer = s_jpeg_work, .working_buffer_size = JPEG_WORK_BYTES}};
    esp_jpeg_image_output_t image = {0};
    esp_err_t err = esp_jpeg_decode(&config, &image);
    if (err != ESP_OK) return err;
    return camera_rgb565_view(s_decoded, image.output_len / 2, image.width, image.height,
        s_image, TFT_WIDTH, TFT_HEIGHT, rotation, true) ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

static void camera_task(void *argument)
{
    (void)argument;
    int64_t start_after = 0, powered_at = 0, stream_started_at = 0, fps_at = 0;
    unsigned fps_frames = 0, fps_received = 0;
    for (;;) {
        if (s_observer) usb_host_client_handle_events(s_observer, pdMS_TO_TICKS(20));
        else vTaskDelay(pdMS_TO_TICKS(20));
        expire_photo();
        int64_t now = esp_timer_get_time();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool preview_wanted = s.wanted, wanted = s.wanted || s_photo.pending;
        bool photo_pending = s_photo.pending, photo_cancel = s_photo.cancel;
        int64_t photo_deadline = s_photo.deadline;
        bool powered = s.powered, restart = s.restart, fatal = s.fatal;
        bool fault = s.fault_latched, vbus = s.vbus, disconnected = s.disconnected;
        uint8_t probe_address = s.probe_address, address = s.uvc_address, index = s.stream_index;
        bool uvc_ready = s.uvc_ready, usb_present = s.usb_present;
        unsigned revision = s.device_revision;
        int64_t last_frame_at = s.last_frame_at;
        s.restart = s.disconnected = false; s.probe_address = 0;
        s.stack_free = uxTaskGetStackHighWaterMark(NULL);
        xSemaphoreGive(s_lock);
        if (vbus && !gpio_get_level(USB_FAULT)) {
            gpio_set_level(USB_ENABLE, 0);
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s.fault_latched = true; ++s.faults; s.vbus = false;
            xSemaphoreGive(s_lock);
            fault = true;
            status("power_fault", "USB 摄像头供电故障，已关闭 USB-A 的 5V。\n\n检查摄像头和接口，再点网页“重试摄像头”。", ESP_FAIL);
        }
        if (photo_pending && (photo_cancel || now >= photo_deadline || !powered || fault || fatal || restart)) {
            finish_photo(now >= photo_deadline ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE, NULL);
            wanted = preview_wanted; photo_pending = false;
        }
        if (!wanted || !powered || restart || fault || fatal) {
            gpio_set_level(USB_ENABLE, 0);
            esp_err_t close_err = close_stream();
            if (s_probe) { usb_host_device_close(s_observer, s_probe); s_probe = NULL; }
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s.vbus = false;
            xSemaphoreGive(s_lock);
            if (!s_stream) free_images();
            if (!wanted) {
                tft_demo_video_enable(false);
                status("off", "摄像头已关闭。SW9 或网页可以开启。", close_err);
            } else if (!powered) status("no_power", "底板未检测到供电，USB-A 已关闭。\n\n请给底板 Type-C 接 5V 电源。", ESP_ERR_INVALID_STATE);
            if (restart) {
                start_after = now + 300000;
                s_candidate_count = s_candidate_position = s_loaded_revision = 0;
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s.usb_present = s.uvc_ready = false;
                s.received = s.rendered = s.skipped = s.decode_errors = 0;
                s.width = s.height = s.format = s.mode_count = s.reported_modes = 0;
                s.vid = s.pid = s.endpoint_mps = 0; s.last_frame_at = 0;
                s.source_fps = s.receive_fps = s.preview_fps = 0;
                xSemaphoreGive(s_lock);
            }
            continue;
        }
        if (disconnected) {
            close_stream();
            if (s_probe) { usb_host_device_close(s_observer, s_probe); s_probe = NULL; }
            s_candidate_count = s_candidate_position = s_loaded_revision = 0;
            xSemaphoreTake(s_lock, portMAX_DELAY); ++s.disconnects; xSemaphoreGive(s_lock);
            status("waiting", "摄像头已拔出，等待重新插入 USB-A。\n\nSW9 可退出预览。", ESP_OK);
        }
        if (!vbus) {
            if (now < start_after) continue;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s.usb_present = s.uvc_ready = false;
            memset(&s.failure, 0, sizeof(s.failure));
            xSemaphoreGive(s_lock);
            s_candidate_count = s_candidate_position = s_loaded_revision = 0;
            /* Reserve mandatory internal USB resources before allocating optional image buffers. */
            esp_err_t err = install_host();
            if (err == ESP_OK && preview_wanted) err = allocate_images();
            if (err != ESP_OK) {
                char hint[256];
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s.fatal = true;
                snprintf(hint, sizeof(hint), "摄像头启动失败：%s\n%s\n内部 RAM %u KB，最大连续块 %u KB。网页有完整内存诊断。",
                    s.failure.stage, esp_err_to_name(err), (unsigned)(s.failure.free_internal / 1024),
                    (unsigned)(s.failure.largest_internal / 1024));
                xSemaphoreGive(s_lock);
                /* An internal-RAM failure can still be shown using the PSRAM video buffer. */
                tft_demo_video_enable(true);
                status("error", hint, err);
                continue;
            }
            gpio_set_level(USB_ENABLE, 1);
            xSemaphoreTake(s_lock, portMAX_DELAY); s.vbus = true; xSemaphoreGive(s_lock);
            powered_at = now; fps_at = now; fps_frames = fps_received = 0;
            status("enumerating", "USB-A 已供电，正在识别摄像头。\n\n摄像头接底板 USB-A；核心板 USB2 留空。", ESP_OK);
            continue;
        }
        if (probe_address) inspect_device(probe_address);
        if (uvc_ready && revision != s_loaded_revision && !s_stream) {
            esp_err_t err = load_modes(address, index);
            s_loaded_revision = revision;
            if (err != ESP_OK) {
                status("unsupported", "已识别 UVC 摄像头，但未找到适合 ESP32-S3 全速 USB 的 MJPEG/低带宽 YUY2 模式。\n\n网页有实际格式列表。", err);
            }
        }
        if (photo_pending && uvc_ready && s.profiles) {
            xSemaphoreTake(s_lock, portMAX_DELAY); s_photo.processing = true; xSemaphoreGive(s_lock);
            capture_on_camera_task(address, index);
            stream_started_at = esp_timer_get_time();
            xSemaphoreTake(s_lock, portMAX_DELAY); s.last_frame_at = 0; xSemaphoreGive(s_lock);
            continue;
        }
        if (uvc_ready && !s_stream && s_candidate_position < s_candidate_count) {
            esp_err_t err = open_next_mode(address, index);
            if (err == ESP_OK) stream_started_at = esp_timer_get_time();
            else if (s_candidate_position >= s_candidate_count)
                status("unsupported", "UVC 设备已识别，但可用的小分辨率模式均未成功打开。\n\n请查看网页的格式、包长及错误码。", err);
            continue;
        }
        if (s_stream) {
            const uvc_host_frame_t *frame;
            if (xQueueReceive(s_frames, &frame, 0) == pdTRUE) {
                esp_err_t err = decode_frame(frame);
                /* Decoding copies into our fixed work buffer; promptly recycle the USB frame.
                   No camera frame is written to Flash, NVS, SD or a filesystem. */
                uvc_host_frame_return(s_stream, (uvc_host_frame_t *)frame);
                if (err == ESP_OK) {
                    status("streaming", "摄像头画面正在显示。SW9 或网页可退出预览。", ESP_OK);
                    bool displayed = tft_demo_video_submit(s_image, TFT_WIDTH * TFT_HEIGHT);
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    if (displayed) { ++s.rendered; s.last_frame_at = esp_timer_get_time(); }
                    xSemaphoreGive(s_lock);
                } else {
                    xSemaphoreTake(s_lock, portMAX_DELAY); ++s.decode_errors; s.last_error = err; xSemaphoreGive(s_lock);
                }
            }
            xSemaphoreTake(s_lock, portMAX_DELAY); last_frame_at = s.last_frame_at; xSemaphoreGive(s_lock);
            if (now - (last_frame_at > stream_started_at ? last_frame_at : stream_started_at) > 6000000) {
                close_stream();
                if (s_candidate_position >= s_candidate_count)
                    status("no_frames", "已打开 UVC 流，但 6 秒内没有可显示的新画面。\n\n请看网页收帧/解码错误；可重试或换支持全速 MJPEG 的摄像头。", ESP_ERR_TIMEOUT);
                else status("retrying", "当前模式没有有效画面，正在尝试下一个模式……", ESP_ERR_TIMEOUT);
            }
        } else if (!uvc_ready && now - powered_at > 10000000) {
            status(usb_present ? "not_uvc" : "waiting", usb_present
                ? "USB 设备已识别，但尚未发现可用的 UVC 视频接口。\n\n网页可查看 VID/PID。"
                : "尚未识别 USB 设备。\n\n检查 USB-A 供电、摄像头线、D+/D−焊接；核心板 USB2 留空。", ESP_ERR_NOT_FOUND);
        }
        if (now - fps_at >= 1000000) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s.preview_fps = (s.rendered - fps_frames) * 1000000.0f / (now - fps_at);
            s.receive_fps = (s.received - fps_received) * 1000000.0f / (now - fps_at);
            fps_frames = s.rendered;
            fps_received = s.received;
            xSemaphoreGive(s_lock);
            fps_at = now;
        }
    }
}

esp_err_t camera_preview_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_frames = xQueueCreate(1, sizeof(uvc_host_frame_t *));
    if (!s_lock || !s_frames) return ESP_ERR_NO_MEM;
    gpio_config_t output = {.pin_bit_mask = 1ULL << USB_ENABLE, .mode = GPIO_MODE_OUTPUT};
    esp_err_t err = gpio_config(&output);
    gpio_set_level(USB_ENABLE, 0);
    gpio_config_t input = {.pin_bit_mask = 1ULL << USB_FAULT, .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE};
    if (err == ESP_OK) err = gpio_config(&input);
    if (err != ESP_OK) { s.last_error = err; return err; }
    chat_text_copy(s.phase, sizeof(s.phase), "off");
    chat_text_copy(s.hint, sizeof(s.hint), "摄像头默认关闭。SW9 或网页可开启。USB2 留空。");
    s.rotation = 90;
    if (xTaskCreatePinnedToCore(camera_task, "camera_preview", 8192, NULL, 2, NULL, 1) != pdPASS) return ESP_ERR_NO_MEM;
    s.initialized = true;
    return ESP_OK;
}

void camera_preview_power(bool powered)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY); s.powered = powered; xSemaphoreGive(s_lock);
    if (!powered) gpio_set_level(USB_ENABLE, 0);
}

esp_err_t camera_preview_action(const char *action)
{
    if (!s_lock || !s.initialized) return ESP_ERR_INVALID_STATE;
    if (!action) return ESP_ERR_INVALID_ARG;
    if (!strcmp(action, "camera_color_test")) { tft_demo_color_test(); return ESP_OK; }
    if (!strcmp(action, "camera_rotate")) {
        xSemaphoreTake(s_lock, portMAX_DELAY); s.rotation = s.rotation == 90 ? 270 : 90; xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool enable = s.wanted;
    if (!strcmp(action, "camera_on") || !strcmp(action, "camera_retry")) enable = true;
    else if (!strcmp(action, "camera_off")) enable = false;
    else if (!strcmp(action, "camera_toggle")) enable = !enable;
    else { xSemaphoreGive(s_lock); return ESP_ERR_INVALID_ARG; }
    if (enable && !s.powered) { xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE; }
    /* Repeated "open camera" calls keep a healthy preview running. Explicit
       retry, or reopening after an error, still restarts enumeration. */
    if (enable && s.wanted && !strcmp(action, "camera_on") && !s.fatal && !s.fault_latched) {
        xSemaphoreGive(s_lock); return ESP_OK;
    }
    if (s_photo.pending) s_photo.cancel = true;
    s.wanted = enable; s.restart = enable;
    s.fatal = s.fault_latched = false;
    xSemaphoreGive(s_lock);
    if (!enable) { gpio_set_level(USB_ENABLE, 0); tft_demo_video_enable(false); }
    return ESP_OK;
}

bool camera_preview_live(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool live = s.wanted && s.vbus && s.streaming && s.last_frame_at && esp_timer_get_time() - s.last_frame_at < 2000000;
    xSemaphoreGive(s_lock);
    return live;
}

void camera_preview_get_status(camera_preview_status_t *state)
{
    if (!state) return;
    memset(state, 0, sizeof(*state));
    state->last_error = ESP_ERR_INVALID_STATE;
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    state->initialized = s.initialized;
    state->powered = s.powered;
    state->enabled = s.wanted;
    state->vbus_enabled = s.vbus;
    state->stream_open = s.streaming;
    state->power_fault = s.fault_latched;
    state->live = s.wanted && s.vbus && s.streaming && s.last_frame_at &&
        esp_timer_get_time() - s.last_frame_at < 2000000;
    state->last_error = s.last_error;
    memcpy(state->phase, s.phase, sizeof(state->phase));
    memcpy(state->hint, s.hint, sizeof(state->hint));
    xSemaphoreGive(s_lock);
}

void camera_preview_add_state(cJSON *root)
{
    cJSON *camera = cJSON_AddObjectToObject(root, "camera");
    if (!s_lock) { cJSON_AddBoolToObject(camera, "initialized", false); return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    cJSON_AddBoolToObject(camera, "initialized", s.initialized);
    cJSON_AddBoolToObject(camera, "powered", s.powered);
    cJSON_AddBoolToObject(camera, "enabled", s.wanted);
    cJSON_AddBoolToObject(camera, "vbus_enabled", s.vbus);
    cJSON_AddBoolToObject(camera, "usb_present", s.usb_present);
    cJSON_AddBoolToObject(camera, "uvc_present", s.uvc_ready);
    cJSON_AddBoolToObject(camera, "stream_open", s.streaming);
    cJSON_AddBoolToObject(camera, "power_fault", s.fault_latched);
    cJSON_AddStringToObject(camera, "phase", s.phase);
    cJSON_AddStringToObject(camera, "hint", s.hint);
    cJSON_AddStringToObject(camera, "speed", s.speed);
    char identity[16]; snprintf(identity, sizeof(identity), "%04x:%04x", s.vid, s.pid);
    cJSON_AddStringToObject(camera, "vid_pid", identity);
    cJSON_AddNumberToObject(camera, "device_address", s.address);
    cJSON_AddNumberToObject(camera, "max_in_packet", s.endpoint_mps);
    cJSON_AddNumberToObject(camera, "width", s.width);
    cJSON_AddNumberToObject(camera, "height", s.height);
    cJSON_AddStringToObject(camera, "format", s.format == CAMERA_FORMAT_MJPEG ? "MJPEG" : s.format == CAMERA_FORMAT_YUY2 ? "YUY2" : "");
    cJSON_AddNumberToObject(camera, "source_fps", s.source_fps);
    cJSON_AddNumberToObject(camera, "receive_fps", s.receive_fps);
    cJSON_AddNumberToObject(camera, "processed_fps", s.preview_fps);
    cJSON_AddNumberToObject(camera, "received_frames", s.received);
    cJSON_AddNumberToObject(camera, "submitted_frames", s.rendered);
    cJSON_AddNumberToObject(camera, "rotation", s.rotation);
    cJSON_AddStringToObject(camera, "scale_mode", "center_crop_fill");
    cJSON_AddBoolToObject(camera, "recording_to_storage", false);
    cJSON_AddNumberToObject(camera, "retained_history_frames", 0);
    cJSON_AddNumberToObject(camera, "skipped_frames", s.skipped);
    cJSON_AddNumberToObject(camera, "decode_errors", s.decode_errors);
    cJSON_AddNumberToObject(camera, "transfer_errors", s.transfer_errors);
    cJSON_AddNumberToObject(camera, "frame_overflows", s.overflows);
    cJSON_AddNumberToObject(camera, "frame_underflows", s.underflows);
    cJSON_AddNumberToObject(camera, "disconnects", s.disconnects);
    cJSON_AddNumberToObject(camera, "power_faults", s.faults);
    cJSON_AddNumberToObject(camera, "open_attempts", s.attempts);
    cJSON_AddNumberToObject(camera, "stack_free", s.stack_free);
    cJSON_AddStringToObject(camera, "last_error", esp_err_to_name(s.last_error));
    cJSON_AddStringToObject(camera, "init_stage", s.init_stage);
    if (s.failure.stage[0]) {
        cJSON *failure = cJSON_AddObjectToObject(camera, "failure");
        cJSON_AddStringToObject(failure, "stage", s.failure.stage);
        cJSON_AddStringToObject(failure, "error", esp_err_to_name(s.failure.error));
        cJSON_AddNumberToObject(failure, "requested_bytes", s.failure.requested_bytes);
        cJSON_AddNumberToObject(failure, "requested_caps", s.failure.requested_caps);
        cJSON_AddNumberToObject(failure, "free_internal_heap", s.failure.free_internal);
        cJSON_AddNumberToObject(failure, "largest_internal_block", s.failure.largest_internal);
        cJSON_AddNumberToObject(failure, "free_dma_heap", s.failure.free_dma);
        cJSON_AddNumberToObject(failure, "largest_dma_block", s.failure.largest_dma);
        cJSON_AddNumberToObject(failure, "free_psram", s.failure.free_psram);
        cJSON_AddNumberToObject(failure, "largest_psram_block", s.failure.largest_psram);
    }
    cJSON_AddNumberToObject(camera, "total_modes", s.mode_count);
    cJSON *modes = cJSON_AddArrayToObject(camera, "modes");
    for (unsigned i = 0; i < s.reported_modes; ++i) {
        const camera_mode_t *mode = s.modes + i;
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "format", mode->format == CAMERA_FORMAT_MJPEG ? "MJPEG" : mode->format == CAMERA_FORMAT_YUY2 ? "YUY2" : "Other");
        cJSON_AddNumberToObject(item, "width", mode->width);
        cJSON_AddNumberToObject(item, "height", mode->height);
        cJSON_AddNumberToObject(item, "fps", mode->interval ? 10000000.0 / mode->interval : 0);
        cJSON_AddBoolToObject(item, "candidate", mode->score != UINT64_MAX);
        if (s.profiles) {
            const uvc_host_frame_info_t *profile = s.profiles + i;
            if (profile->interval_type) {
                cJSON *rates = cJSON_AddArrayToObject(item, "available_fps");
                unsigned count = profile->interval_type;
                if (count > CONFIG_UVC_INTERVAL_ARRAY_SIZE) count = CONFIG_UVC_INTERVAL_ARRAY_SIZE;
                for (unsigned r = 0; r < count; ++r)
                    if (profile->interval[r]) cJSON_AddItemToArray(rates, cJSON_CreateNumber(10000000.0 / profile->interval[r]));
            } else if (profile->interval_min && profile->interval_max >= profile->interval_min) {
                cJSON_AddNumberToObject(item, "minimum_fps", 10000000.0 / profile->interval_max);
                cJSON_AddNumberToObject(item, "maximum_fps", 10000000.0 / profile->interval_min);
                cJSON_AddNumberToObject(item, "interval_step_100ns", profile->interval_step);
            }
        }
        cJSON_AddItemToArray(modes, item);
    }
    xSemaphoreGive(s_lock);
    tft_video_metrics_t video;
    tft_demo_video_metrics(&video);
    cJSON_AddNumberToObject(camera, "displayed_frames", video.displayed_frames);
    cJSON_AddNumberToObject(camera, "preview_fps", video.fps);
    cJSON_AddNumberToObject(camera, "replaced_display_frames", video.overwritten_frames);
    cJSON_AddNumberToObject(camera, "pending_display_frames", video.pending_frames);
    cJSON_AddStringToObject(camera, "panel_color_order", tft_demo_color_bgr() ? "BGR" : "RGB");
#ifdef CONFIG_APP_TFT_ROTATE_180
    cJSON_AddNumberToObject(camera, "panel_rotation", 180);
#else
    cJSON_AddNumberToObject(camera, "panel_rotation", 0);
#endif
    cJSON_AddNumberToObject(camera, "preview_fps_limit", CONFIG_APP_CAMERA_PREVIEW_FPS);
    cJSON_AddNumberToObject(camera, "vbus_en_gpio", 21);
    cJSON_AddNumberToObject(camera, "fault_gpio", 47);
    cJSON_AddNumberToObject(camera, "dp_gpio", 20);
    cJSON_AddNumberToObject(camera, "dm_gpio", 19);
}

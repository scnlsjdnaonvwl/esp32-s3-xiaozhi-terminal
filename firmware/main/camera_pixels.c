#include "camera_pixels.h"
#include <limits.h>
#include <string.h>

uint32_t camera_select_interval(uint32_t def, const uint32_t *values, size_t count,
                                uint32_t minimum, uint32_t maximum, uint32_t step,
                                unsigned target_fps)
{
    if (!target_fps || target_fps > 60) return 0;
    uint32_t wanted = 10000000U / target_fps;
    if (count) {
        if (!values) return 0;
        uint32_t slower = UINT32_MAX, slowest = 0;
        for (size_t i = 0; i < count; ++i) {
            uint32_t interval = values[i];
            if (!interval || interval > 100000000U) continue;
            if (interval > slowest) slowest = interval;
            if (interval >= wanted && interval < slower) slower = interval;
        }
        return slower != UINT32_MAX ? slower : slowest;
    }
    if (minimum && maximum >= minimum && maximum <= 100000000U) {
        uint32_t chosen = wanted < minimum ? minimum : wanted > maximum ? maximum : wanted;
        if (step) {
            uint64_t steps = ((uint64_t)chosen - minimum + step - 1) / step;
            uint64_t rounded = minimum + steps * step;
            chosen = rounded <= maximum ? rounded : minimum + ((maximum - minimum) / step) * step;
        }
        return chosen;
    }
    return def && def <= 100000000U ? def : 0;
}

uint64_t camera_mode_score(unsigned format, unsigned width, unsigned height, uint32_t interval)
{
    if (!width || !height || width > 640 || height > 480 || !interval) return UINT64_MAX;
    uint64_t pixels = (uint64_t)width * height;
    if (format == CAMERA_FORMAT_MJPEG) return pixels;
    if (format == CAMERA_FORMAT_YUY2 && !(width & 1) && width <= 320 && height <= 240 &&
        pixels * 2 * 10000000ULL / interval <= 800000ULL)
        return (1ULL << 32) + pixels;
    return UINT64_MAX;
}

static void add_interval(unsigned format, unsigned w, unsigned h, uint32_t interval,
                         uint32_t *out, size_t capacity, size_t *used)
{
    if (!interval || interval > 100000000U || *used >= capacity ||
        camera_mode_score(format, w, h, interval) == UINT64_MAX) return;
    for (size_t i = 0; i < *used; ++i) if (out[i] == interval) return;
    out[(*used)++] = interval;
}

size_t camera_collect_intervals(unsigned format, unsigned w, unsigned h,
                               uint32_t def, const uint32_t *values, size_t count,
                               uint32_t minimum, uint32_t maximum, uint32_t step,
                               unsigned target_fps, uint32_t *out, size_t capacity)
{
    if (!out || !capacity) return 0;
    uint32_t preferred = camera_select_interval(def, values, count, minimum, maximum, step, target_fps);
    if (!preferred) return 0;
    size_t used = 0;
    add_interval(format, w, h, preferred, out, capacity, &used);
    if (count) {
        for (size_t i = 0; i < count; ++i)
            if (values[i] >= preferred) add_interval(format, w, h, values[i], out, capacity, &used);
    } else if (minimum && maximum >= minimum) {
        static const unsigned fallbacks[] = {10, 5, 3, 1};
        for (unsigned i = 0; i < sizeof(fallbacks) / sizeof(fallbacks[0]); ++i) {
            if (fallbacks[i] > target_fps) continue;
            uint32_t interval = camera_select_interval(def, NULL, 0, minimum, maximum, step, fallbacks[i]);
            if (interval >= preferred) add_interval(format, w, h, interval, out, capacity, &used);
        }
    }
    for (size_t i = 1; i < used; ++i) {
        uint32_t interval = out[i]; size_t j = i;
        while (j && out[j-1] > interval) { out[j] = out[j-1]; --j; }
        out[j] = interval;
    }
    return used;
}

bool camera_jpeg_full_dimensions(const uint8_t *data, size_t size, unsigned *width, unsigned *height)
{
    if (!data || !width || !height || size < 4 || data[0] != 0xff || data[1] != 0xd8) return false;
    size_t position = 2;
    while (position < size) {
        if (data[position++] != 0xff) return false;
        while (position < size && data[position] == 0xff) ++position;
        if (position >= size) return false;
        uint8_t marker = data[position++];
        if (marker == 0xda || marker == 0xd9 || marker == 0) return false;
        if (marker == 0x01 || (marker >= 0xd0 && marker <= 0xd8)) continue;
        if (size - position < 2) return false;
        size_t length = ((unsigned)data[position] << 8) | data[position+1];
        if (length < 2 || length > size - position) return false;
        if (marker == 0xc0) {
            if (length < 8 || data[position+2] != 8) return false;
            unsigned h = ((unsigned)data[position+3] << 8) | data[position+4];
            unsigned w = ((unsigned)data[position+5] << 8) | data[position+6];
            if (!w || !h || w > 4096 || h > 3072 || (uint64_t)w * h > 8388608) return false;
            *width = w; *height = h;
            return true;
        }
        if (marker >= 0xc1 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc)
            return false; /* The selected JPEG decoder requires baseline JPEG. */
        position += length;
    }
    return false;
}

bool camera_jpeg_dimensions(const uint8_t *data, size_t size, unsigned *width, unsigned *height)
{
    unsigned w, h;
    if (!width || !height || !camera_jpeg_full_dimensions(data, size, &w, &h) || w > 640 || h > 480)
        return false;
    *width = w; *height = h;
    return true;
}

typedef struct {
    unsigned sw, sh, rotation, width, height, x0, y0, crop_w, crop_h, crop_x, crop_y;
} viewport_t;

static bool viewport(unsigned sw, unsigned sh, unsigned dw, unsigned dh,
                     unsigned rotation, bool fill, viewport_t *v)
{
    if (!sw || !sh || !dw || !dh || sw > 640 || sh > 480 || dw > 640 || dh > 480 ||
        (rotation != 0 && rotation != 90 && rotation != 180 && rotation != 270)) return false;
    unsigned rw = rotation == 90 || rotation == 270 ? sh : sw;
    unsigned rh = rotation == 90 || rotation == 270 ? sw : sh;
    *v = (viewport_t){.sw = sw, .sh = sh, .rotation = rotation,
        .width = dw, .height = dh, .crop_w = rw, .crop_h = rh};
    if (fill) {
        if (rw * dh > rh * dw) v->crop_w = rh * dw / dh;
        else v->crop_h = rw * dh / dw;
        if (!v->crop_w) v->crop_w = 1;
        if (!v->crop_h) v->crop_h = 1;
        v->crop_x = (rw - v->crop_w) / 2;
        v->crop_y = (rh - v->crop_h) / 2;
    } else if (rw * dh > rh * dw) {
        v->height = rh * dw / rw;
    } else {
        v->width = rw * dh / rh;
    }
    if (!v->width) v->width = 1;
    if (!v->height) v->height = 1;
    v->x0 = (dw - v->width) / 2; v->y0 = (dh - v->height) / 2;
    return true;
}

static void source_xy(const viewport_t *v, unsigned x, unsigned y, unsigned *sx, unsigned *sy)
{
    unsigned rx = v->crop_x + x * v->crop_w / v->width;
    unsigned ry = v->crop_y + y * v->crop_h / v->height;
    switch (v->rotation) {
    case 90: *sx = ry; *sy = v->sh - 1 - rx; break;
    case 180: *sx = v->sw - 1 - rx; *sy = v->sh - 1 - ry; break;
    case 270: *sx = v->sw - 1 - ry; *sy = rx; break;
    default: *sx = rx; *sy = ry; break;
    }
}

bool camera_rgb565_view(const uint16_t *src, size_t pixels, unsigned sw, unsigned sh,
                       uint16_t *dst, unsigned dw, unsigned dh, unsigned rotation, bool fill)
{
    viewport_t v;
    if (!src || !dst || !viewport(sw, sh, dw, dh, rotation, fill, &v) || pixels < (size_t)sw * sh)
        return false;
    if (!fill) memset(dst, 0, (size_t)dw * dh * sizeof(uint16_t));
    for (unsigned y = 0; y < v.height; ++y) {
        for (unsigned x = 0; x < v.width; ++x) {
            unsigned sx, sy; source_xy(&v, x, y, &sx, &sy);
            dst[(y+v.y0)*dw+x+v.x0] = src[sy*sw+sx];
        }
    }
    return true;
}

bool camera_rgb565_fit(const uint16_t *src, size_t pixels, unsigned sw, unsigned sh,
                       uint16_t *dst, unsigned dw, unsigned dh)
{
    return camera_rgb565_view(src, pixels, sw, sh, dst, dw, dh, 0, false);
}

static int clip(int value) { return value < 0 ? 0 : value > 255 ? 255 : value; }
static uint16_t yuv_pixel(unsigned y, unsigned u, unsigned v)
{
    int c = (int)y - 16, d = (int)u - 128, e = (int)v - 128;
    if (c < 0) c = 0;
    unsigned r = clip((298*c + 409*e + 128) >> 8);
    unsigned g = clip((298*c - 100*d - 208*e + 128) >> 8);
    unsigned b = clip((298*c + 516*d + 128) >> 8);
    uint16_t color = ((r & 248) << 8) | ((g & 252) << 3) | (b >> 3);
    return (color >> 8) | (color << 8); /* SPI wire byte order, matching TFT. */
}

bool camera_yuy2_view(const uint8_t *src, size_t bytes, unsigned sw, unsigned sh,
                     uint16_t *dst, unsigned dw, unsigned dh, unsigned rotation, bool fill)
{
    viewport_t v;
    if (!src || !dst || (sw & 1) || !viewport(sw, sh, dw, dh, rotation, fill, &v) ||
        bytes < (size_t)sw * sh * 2) return false;
    if (!fill) memset(dst, 0, (size_t)dw * dh * sizeof(uint16_t));
    for (unsigned y = 0; y < v.height; ++y) {
        for (unsigned x = 0; x < v.width; ++x) {
            unsigned sx, sy; source_xy(&v, x, y, &sx, &sy);
            const uint8_t *pair = src + ((size_t)sy * sw + (sx & ~1U)) * 2;
            dst[(y+v.y0)*dw+x+v.x0] = yuv_pixel(pair[(sx & 1) ? 2 : 0], pair[1], pair[3]);
        }
    }
    return true;
}

bool camera_yuy2_fit(const uint8_t *src, size_t bytes, unsigned sw, unsigned sh,
                     uint16_t *dst, unsigned dw, unsigned dh)
{
    return camera_yuy2_view(src, bytes, sw, sh, dst, dw, dh, 0, false);
}

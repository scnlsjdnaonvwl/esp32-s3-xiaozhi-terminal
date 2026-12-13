#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { CAMERA_FORMAT_MJPEG = 1, CAMERA_FORMAT_YUY2 = 2 };
/* UVC intervals are in 100ns units. Zero indicates invalid descriptors. */
uint32_t camera_select_interval(uint32_t default_interval, const uint32_t *discrete,
                                size_t count, uint32_t minimum, uint32_t maximum,
                                uint32_t step, unsigned target_fps);
/* Unsupported modes return UINT64_MAX. Prefer low-resolution MJPEG, then
 * only YUY2 modes that fit a conservative Full-Speed payload budget. */
uint64_t camera_mode_score(unsigned format, unsigned width, unsigned height, uint32_t interval);
/* Advertised, bandwidth-safe intervals in fastest-first order, including slower fallbacks. */
size_t camera_collect_intervals(unsigned format, unsigned width, unsigned height,
                               uint32_t default_interval, const uint32_t *discrete, size_t count,
                               uint32_t minimum, uint32_t maximum, uint32_t step,
                               unsigned target_fps, uint32_t *output, size_t capacity);
bool camera_jpeg_dimensions(const uint8_t *data, size_t size, unsigned *width, unsigned *height);
/* Native snapshot dimensions; independent of the preview decoder's 640x480 cap. */
bool camera_jpeg_full_dimensions(const uint8_t *data, size_t size, unsigned *width, unsigned *height);
bool camera_rgb565_fit(const uint16_t *source, size_t pixels, unsigned width, unsigned height,
                       uint16_t *destination, unsigned out_width, unsigned out_height);
bool camera_yuy2_fit(const uint8_t *source, size_t bytes, unsigned width, unsigned height,
                     uint16_t *destination, unsigned out_width, unsigned out_height);
/* Rotate clockwise by 0/90/180/270 degrees. Fill uses an aspect-preserving
 * center crop; contain uses black bars. No allocation or retained frame history. */
bool camera_rgb565_view(const uint16_t *source, size_t pixels, unsigned width, unsigned height,
                       uint16_t *destination, unsigned out_width, unsigned out_height,
                       unsigned rotation, bool fill);
bool camera_yuy2_view(const uint8_t *source, size_t bytes, unsigned width, unsigned height,
                     uint16_t *destination, unsigned out_width, unsigned out_height,
                     unsigned rotation, bool fill);

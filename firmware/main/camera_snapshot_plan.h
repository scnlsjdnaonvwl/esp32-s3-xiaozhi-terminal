#pragma once
#include <stddef.h>
#include <stdint.h>
#define CAMERA_SNAPSHOT_MAX_BYTES (1024U * 1024U)
/* Smaller scores select more native pixels. YUY2 must fit Full-Speed bandwidth
 * at an advertised interval; no fabricated FPS, resizing or software upscaling. */
uint64_t camera_snapshot_score(unsigned format, unsigned width, unsigned height, uint32_t interval);

#include "camera_snapshot_plan.h"
#include "camera_pixels.h"
#include <limits.h>

uint64_t camera_snapshot_score(unsigned format, unsigned w, unsigned h, uint32_t interval)
{
    uint64_t pixels = (uint64_t)w * h;
    if (!w || !h || w > 4096 || h > 3072 || pixels > 8388608 ||
        !interval || interval > 20000000U) return UINT64_MAX;
    if (format == CAMERA_FORMAT_YUY2) {
        if ((w & 7) || (h & 7) || pixels * 2 > CAMERA_SNAPSHOT_MAX_BYTES ||
            pixels * 2 * 10000000ULL / interval > 800000ULL) return UINT64_MAX;
    } else if (format != CAMERA_FORMAT_MJPEG) return UINT64_MAX;
    return (8388608ULL - pixels) * 2 + (format == CAMERA_FORMAT_YUY2);
}

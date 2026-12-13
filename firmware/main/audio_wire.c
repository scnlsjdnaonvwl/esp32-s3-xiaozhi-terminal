#include "audio_wire.h"

bool audio_wire_view(unsigned protocol, const uint8_t *p, size_t size,
                     const uint8_t **opus, size_t *opus_size)
{
    if (!p || !opus || !opus_size || !size) return false;
    size_t header = 0, payload = size;
    if (protocol == 2) {
        if (size < 16 || p[0] != 0 || p[1] != 2 || p[2] != 0 || p[3] != 0) return false;
        header = 16;
        payload = ((uint32_t)p[12] << 24) | ((uint32_t)p[13] << 16) |
                  ((uint32_t)p[14] << 8) | p[15];
    } else if (protocol == 3) {
        if (size < 4 || p[0] != 0) return false;
        header = 4;
        payload = ((unsigned)p[2] << 8) | p[3];
    } else if (protocol != 1) return false;
    if (!payload || payload != size - header || payload > 8192) return false;
    *opus = p + header;
    *opus_size = payload;
    return true;
}

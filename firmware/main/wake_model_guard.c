#include "wake_model_guard.h"
#include <string.h>

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}

bool wake_model_header_valid(const uint8_t *header, size_t bytes, size_t partition_bytes)
{
    if (!header || bytes < WAKE_MODEL_HEADER_BYTES || partition_bytes < WAKE_MODEL_IMAGE_BYTES ||
        le32(header) != 1 || !memchr(header+4, 0, 32) ||
        strcmp((const char *)header+4, "wn9_nihaoxiaozhi_tts") || le32(header+36) != 3) return false;
    const char *names[] = {"_MODEL_INFO_", "wn9_index", "wn9_data"};
    unsigned seen = 0;
    uint32_t ends[3], starts[3];
    for (unsigned i = 0; i < 3; ++i) {
        const uint8_t *file = header+40+40*i;
        if (!memchr(file, 0, 32)) return false;
        unsigned name;
        for (name = 0; name < 3; ++name) if (!strcmp((const char *)file, names[name])) break;
        if (name == 3 || (seen & (1U<<name))) return false;
        seen |= 1U<<name;
        uint32_t start = le32(file+32), length = le32(file+36);
        if (start < WAKE_MODEL_HEADER_BYTES || start >= WAKE_MODEL_IMAGE_BYTES ||
            !length || length > WAKE_MODEL_IMAGE_BYTES-start) return false;
        starts[i] = start; ends[i] = start+length;
        for (unsigned j = 0; j < i; ++j) if (start < ends[j] && starts[j] < ends[i]) return false;
    }
    return seen == 7;
}

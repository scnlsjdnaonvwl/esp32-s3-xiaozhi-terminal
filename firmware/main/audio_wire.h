#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Validate XiaoZhi binary WebSocket versions 1/2/3 without unaligned loads.
 * A view borrows the input packet and is valid only while that packet lives. */
bool audio_wire_view(unsigned protocol, const uint8_t *packet, size_t size,
                     const uint8_t **opus, size_t *opus_size);

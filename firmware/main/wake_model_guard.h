#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define WAKE_MODEL_HEADER_BYTES 160U
#define WAKE_MODEL_IMAGE_BYTES 291042U
#define WAKE_MODEL_IMAGE_CRC32 0xc30e836eU
/* Validate the fixed public model format before entering the vendor loader. */
bool wake_model_header_valid(const uint8_t *header, size_t bytes, size_t partition_bytes);

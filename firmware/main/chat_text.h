#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

uint32_t chat_utf8_next(const char **cursor);
bool chat_utf8_valid(const char *text);
void chat_text_copy(char *out, size_t capacity, const char *text);
bool chat_text_append(char *out, size_t capacity, const char *text, bool newline);

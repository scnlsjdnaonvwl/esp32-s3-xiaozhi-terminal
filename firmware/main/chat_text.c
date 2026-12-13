#include "chat_text.h"
#include <string.h>

uint32_t chat_utf8_next(const char **cursor)
{
    const unsigned char *p = (const unsigned char *)*cursor;
    uint32_t value;
    unsigned length;
    if (!*p) return 0;
    if (*p < 0x80) { *cursor += 1; return *p; }
    if (*p >= 0xc2 && *p <= 0xdf) { value = *p & 31; length = 2; }
    else if (*p >= 0xe0 && *p <= 0xef) { value = *p & 15; length = 3; }
    else if (*p >= 0xf0 && *p <= 0xf4) { value = *p & 7; length = 4; }
    else { *cursor += 1; return 0xfffd; }
    for (unsigned i = 1; i < length; ++i) {
        if (!p[i] || (p[i] & 0xc0) != 0x80) { *cursor += 1; return 0xfffd; }
        value = (value << 6) | (p[i] & 63);
    }
    if ((length == 2 && value < 0x80) || (length == 3 && value < 0x800) ||
        (length == 4 && value < 0x10000) || (value >= 0xd800 && value <= 0xdfff) || value > 0x10ffff) {
        *cursor += 1;
        return 0xfffd;
    }
    *cursor += length;
    return value;
}

bool chat_utf8_valid(const char *text)
{
    if (!text) return false;
    while (*text) {
        const char *before = text;
        uint32_t cp = chat_utf8_next(&text);
        /* U+FFFD itself is a valid input character. */
        if (cp == 0xfffd && !(text - before == 3 && (unsigned char)before[0] == 0xef &&
                              (unsigned char)before[1] == 0xbf && (unsigned char)before[2] == 0xbd)) return false;
        if (cp < 32 && cp != '\n' && cp != '\r' && cp != '\t') return false;
    }
    return true;
}

void chat_text_copy(char *out, size_t capacity, const char *text)
{
    if (!out || !capacity) return;
    if (!text) { out[0] = 0; return; }
    size_t length = strlen(text);
    if (length >= capacity) {
        length = capacity - 1;
        while (length && ((unsigned char)text[length] & 0xc0) == 0x80) --length;
    }
    memcpy(out, text, length);
    out[length] = 0;
}

bool chat_text_append(char *out, size_t capacity, const char *text, bool newline)
{
    size_t used = strlen(out), extra = strlen(text);
    size_t separator = newline && used ? 1 : 0;
    if (used + separator + extra >= capacity) return false;
    if (separator) out[used++] = '\n';
    memcpy(out + used, text, extra + 1);
    return true;
}

#ifndef FASTCHAT_UTF8_SCALAR_H
#define FASTCHAT_UTF8_SCALAR_H
#include <stddef.h>

/* A positive result is one complete scalar. Zero is incomplete, and -1 is
   malformed. An incomplete leading sequence may still fail after more bytes. */
static inline int utf8_scalar_width(const unsigned char *bytes, size_t length) {
    if (!length) return 0;
    unsigned first ← bytes[0];
    int width ← first < 0x80 ? 1 : first >= 0xc2 && first <= 0xdf ? 2
        : first >= 0xe0 && first <= 0xef ? 3 : first >= 0xf0 && first <= 0xf4 ? 4 : 0;
    if (!width) return -1;
    if (length < (size_t)width) return 0;
    unsigned codepoint ← first & (width == 1 ? 0x7f : width == 2 ? 0x1f : width == 3 ? 0x0f : 7);
    for (int continuation ← 1; continuation < width; continuation++) {
        unsigned next ← bytes[continuation];
        if ((next & 0xc0) != 0x80) return -1;
        codepoint ← (codepoint << 6) | (next & 0x3f);
    }
    if ((width == 2 && codepoint < 0x80) || (width == 3 && codepoint < 0x800)
        || (width == 4 && codepoint < 0x10000) || codepoint > 0x10ffff
        || (codepoint >= 0xd800 && codepoint <= 0xdfff)) return -1;
    return width;
}

static inline size_t utf8_complete_prefix(const unsigned char *bytes, size_t length, int *valid) {
    size_t position ← 0;
    *valid ← 1;
    while (position < length) {
        int width ← utf8_scalar_width(bytes + position, length - position);
        if (width <= 0) { *valid ← width == 0; return position; }
        position += (size_t)width;
    }
    return position;
}
#endif

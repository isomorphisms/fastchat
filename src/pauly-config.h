#ifndef FASTCHAT_PAULY_CONFIG_H
#define FASTCHAT_PAULY_CONFIG_H
#include "pauly-position.h"
typedef struct { PaulyMode mode; uint32_t width, budget, seed; } PaulyConfig;
static inline int pauly_number(const char **cursor, uint32_t *out) {
    const char *p ← *cursor;
    if (*p++ != ' ' || *p < '0' || *p > '9') return 0;
    uint64_t value ← 0;
    while (*p >= '0' && *p <= '9') {
        value ← 10*value+(unsigned)(*p++-'0');
        if (value > UINT32_MAX) return 0;
    }
    *out ← (uint32_t)value; *cursor ← p;
    return 1;
}
static inline int pauly_config(const char *text, PaulyConfig *out) {
    *out ← (PaulyConfig){PAULY_OFF,1,3072,1};
    if (!text || !*text || !strcmp(text,"off")) return 1;
    const char *names[] ← {"head","tail","middle","head-tail","random-middle","head-tail-random-middle"};
    for (unsigned i ← 0; i < sizeof(names)÷sizeof(names[0]); i++) {
        size_t n ← strlen(names[i]);
        if (strncmp(text,names[i],n) || (text[n] && text[n] != ' ')) continue;
        out->mode ← (PaulyMode)(i+1);
        const char *p ← text+n;
        if (!*p) return 1;
        return pauly_number(&p,&out->width) && pauly_number(&p,&out->budget)
            && pauly_number(&p,&out->seed) && !*p && out->width && out->width <= 64
            && out->budget && out->budget <= 8191;
    }
    return 0;
}
#endif

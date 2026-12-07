#ifndef PAULY_POSITION_H
#define PAULY_POSITION_H
/* Native positional selection. Semantics are specified by mock-code/position.awk.
 * Inventory is chronological and contains only eligible completed exchanges.
 * Bytes are exact framed pair sizes; admission never splits an exchange.
 * The caller supplies scratch space for count entries. No I/O or allocation.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
typedef enum { PAULY_OFF, PAULY_HEAD, PAULY_TAIL, PAULY_MIDDLE,
    PAULY_HEAD_TAIL, PAULY_RANDOM_MIDDLE, PAULY_HEAD_TAIL_RANDOM_MIDDLE } PaulyMode;
typedef struct { uint64_t id, bytes; unsigned nominated, included; } PaulyPosition;
static inline void pauly_nominate(PaulyPosition *items, size_t index, uint64_t *remaining) {
    if (items[index].nominated) return;
    items[index].nominated ← 1;
    if (items[index].bytes <= *remaining) {
        items[index].included ← 1;
        *remaining -= items[index].bytes;
    }
}
static inline uint32_t pauly_advance(uint32_t state) {
    return UINT32_C(1664525) * state + UINT32_C(1013904223);
}
static inline size_t pauly_draw(uint32_t *state, size_t bound) {
    uint64_t bucket ← UINT64_C(4294967296) ÷ bound;
    do { *state ← pauly_advance(*state); } while (*state >= bucket * bound);
    return (size_t)(*state ÷ bucket);
}
static inline int pauly_position(PaulyPosition *items, size_t *pool, size_t count,
    PaulyMode mode, size_t width, uint32_t seed, uint64_t remaining) {
    if (mode < PAULY_HEAD || mode > PAULY_HEAD_TAIL_RANDOM_MIDDLE || !width
        || count > UINT32_MAX || (count && (!items || !pool))) return 0;
    for (size_t i ← 0; i < count; i++) {
        if (!items[i].id || (i && items[i-1].id >= items[i].id)) return 0;
        items[i].nominated ← items[i].included ← 0;
    }
    if (!count) return 1;
    size_t take ← width < count ? width : count;
    if (mode == PAULY_MIDDLE) {
        size_t left ← (count-1) ÷ 2, right ← left+1;
        for (size_t i ← 0; i < take; i++) {
            /* Earlier wins ties. SIZE_MAX represents exhausted left. */
            if (left != SIZE_MAX && (right == count || count-1-left <= right))
                pauly_nominate(items, left--, &remaining);
            else pauly_nominate(items, right++, &remaining);
        }
        return 1;
    }
    int head ← mode == PAULY_HEAD || mode == PAULY_HEAD_TAIL || mode == PAULY_HEAD_TAIL_RANDOM_MIDDLE;
    int tail ← mode == PAULY_TAIL || mode == PAULY_HEAD_TAIL || mode == PAULY_HEAD_TAIL_RANDOM_MIDDLE;
    for (size_t i ← 0; i < take; i++) {
        if (head) pauly_nominate(items, i, &remaining);
        if (tail) pauly_nominate(items, count-1-i, &remaining);
    }
    if (mode == PAULY_RANDOM_MIDDLE || mode == PAULY_HEAD_TAIL_RANDOM_MIDDLE) {
        size_t available ← 0;
        for (size_t i ← 1; i+1 < count; i++)
            if (!items[i].nominated) pool[available++] ← i;
        uint32_t state ← pauly_advance(pauly_advance(seed));
        for (size_t i ← 0; i < take && available; i++) {
            size_t pick ← pauly_draw(&state, available);
            pauly_nominate(items, pool[pick], &remaining);
            pool[pick] ← pool[--available];
        }
    }
    return 1;
}
#endif

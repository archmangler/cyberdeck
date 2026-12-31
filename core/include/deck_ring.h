/* A byte ring between one producer and one consumer, e.g. an interrupt and
 * the main loop. Indices only grow and are masked on use, so every slot is
 * usable. The size must be a power of two. */
#ifndef DECK_RING_H
#define DECK_RING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    volatile uint8_t *buf;
    uint32_t size;
    volatile uint32_t head, tail; /* next write, next read */
} deck_ring_t;

static inline uint32_t deck_ring_used(const deck_ring_t *r) { return r->head - r->tail; }

static inline bool deck_ring_put(deck_ring_t *r, uint8_t b)
{
    uint32_t h = r->head;
    if (h - r->tail >= r->size) {
        return false;
    }
    r->buf[h & (r->size - 1u)] = b;
    r->head = h + 1u; /* publish after the byte is stored */
    return true;
}

static inline int deck_ring_get(deck_ring_t *r) /* -1 if empty */
{
    uint32_t t = r->tail;
    if (t == r->head) {
        return -1;
    }
    int b = r->buf[t & (r->size - 1u)];
    r->tail = t + 1u;
    return b;
}

#endif /* DECK_RING_H */

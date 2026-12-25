#include "deck.h"
#include "deck_port.h"

/* Lock-free single-producer/single-consumer ring. Indices only grow and are
 * masked on use, so full and empty are told apart without a spare slot. */
static deck_event_t queue[DECK_EVENT_QUEUE_LEN];
static volatile uint32_t head; /* next write */
static volatile uint32_t tail; /* next read */

bool deck_event_post(uint16_t type, uint16_t source, uint32_t arg)
{
    uint32_t h = head;
    if (h - tail >= DECK_EVENT_QUEUE_LEN) {
        deck_stats.events_dropped++;
        return false;
    }
    deck_event_t *e = &queue[h & (DECK_EVENT_QUEUE_LEN - 1u)];
    e->type = type;
    e->source = source;
    e->arg = arg;
    e->time_ms = deck_port_millis();
    head = h + 1u; /* publish after the slot is filled */
    deck_stats.events_posted++;
    return true;
}

bool deck_event_pop(deck_event_t *out)
{
    uint32_t t = tail;
    if (t == head) {
        return false;
    }
    *out = queue[t & (DECK_EVENT_QUEUE_LEN - 1u)];
    tail = t + 1u;
    return true;
}

void deck_event_reset(void)
{
    head = 0;
    tail = 0;
}

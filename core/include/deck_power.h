/* Power down: this board, or this board and the one at the other end of the
 * deck link. The peer goes first and must say yes; if it does not, nobody
 * sleeps. Waking up is a restart. */
#ifndef DECK_POWER_H
#define DECK_POWER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DECK_POWER_ACK_MS 3000u  /* how long the peer has to answer */
#define DECK_POWER_WAIT_MS 1500u /* from the decision to sleep: answers, messages and beeps get out */

typedef struct {
    void (*sleep)(void);                   /* does not return on a real board */
    void (*done)(bool ok, const char *msg); /* going down, or why not; may be NULL */
    const char *wake_hint;                 /* "Hold the blue button to wake." */
    bool obey_peer;                        /* act on the peer's "power down", secured links only */
} deck_power_t;

void deck_power_init(const deck_power_t *p); /* also registers `power` */
bool deck_power_down(bool all);              /* false: refused, and done() was told why */
bool deck_power_pending(void);
void deck_power_tick(void);
/* Give it the answers to intents; true if this one was for us. */
bool deck_power_ack(bool ok, const char *msg);
/* For deck_intent_run(). */
bool deck_power_peer_asks(char *msg, size_t len);

#endif /* DECK_POWER_H */

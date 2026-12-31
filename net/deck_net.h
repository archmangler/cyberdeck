/* The deck's door to the outside network: address by DHCP, name lookups,
 * internet time and ping, over any Ethernet-like driver. Runs entirely from
 * the main loop. Nothing listens: only answers to our own requests get in. */
#ifndef DECK_NET_H
#define DECK_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DECK_NET_FRAME_MAX 1514u

typedef struct {
    const char *name;                             /* "ethernet" */
    uint8_t mac[6];
    bool (*send)(const uint8_t *frame, size_t len);
    size_t (*recv)(uint8_t *frame, size_t max);   /* 0 if nothing is waiting */
    unsigned (*link)(void);                       /* Mbit/s, 0 = no cable; cheap to call */
} deck_net_driver_t;

typedef struct {
    bool on;            /* `net on` */
    unsigned mbps;      /* 0 = no cable */
    bool have_addr;
    uint32_t rx, tx, tx_failed;
    uint32_t blocked;   /* unrequested packets sent to us */
    uint32_t synced_ms; /* last internet time, valid if synced */
    bool synced;
} deck_net_status_t;

/* The driver must stay valid. Registers the `net` and `ping` commands. */
void deck_net_init(const deck_net_driver_t *drv);
void deck_net_tick(void); /* every main-loop pass */
void deck_net_enable(bool on);
const deck_net_status_t *deck_net_status(void);

#endif /* DECK_NET_H */

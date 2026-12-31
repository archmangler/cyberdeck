#ifndef H573_ETH_H
#define H573_ETH_H
void h573_eth_read_id(void); /* once, before the instruction cache is on */
void h573_eth_init(void);    /* starts the network (net/deck_net.h) */
#endif

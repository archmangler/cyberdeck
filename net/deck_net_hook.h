#ifndef DECK_NET_HOOK_H
#define DECK_NET_HOOK_H
struct pbuf;
struct netif;
int deck_net_filter(struct pbuf *p, struct netif *inp); /* 1: dropped (and freed) */
#endif

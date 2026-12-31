/* lwIP configuration for DeckOS: IPv4 client only, run from the main loop.
 * Everything not needed is compiled out, so it cannot be attacked: no TCP
 * yet, no IPv6, no multicast, no fragments, no servers. */
#ifndef DECK_LWIPOPTS_H
#define DECK_LWIPOPTS_H

#define NO_SYS 1
#define SYS_LIGHTWEIGHT_PROT 0
#define LWIP_TIMERS 1
#define LWIP_NETCONN 0
#define LWIP_SOCKET 0

#define LWIP_IPV4 1
#define LWIP_IPV6 0
#define LWIP_ARP 1
#define LWIP_ICMP 1
#define LWIP_RAW 1 /* ping */
#define LWIP_UDP 1
#define LWIP_TCP 0
#define LWIP_DHCP 1
#define LWIP_DNS 1
#define LWIP_IGMP 0
#define LWIP_AUTOIP 0
#define LWIP_ACD 0
#define LWIP_DHCP_DOES_ACD_CHECK 0
#define DHCP_DOES_ARP_CHECK 0
#define IP_FORWARD 0 /* never a router */
#define IP_REASSEMBLY 0
#define IP_FRAG 0
#define IP_OPTIONS_ALLOWED 0
#define LWIP_BROADCAST_PING 0
#define LWIP_MULTICAST_PING 0

#define MEM_ALIGNMENT 8
#define MEM_SIZE (8 * 1024)
#define PBUF_POOL_SIZE 8
#define PBUF_POOL_BUFSIZE 1600 /* a whole frame in one piece */
#define MEMP_NUM_UDP_PCB 6
#define MEMP_NUM_RAW_PCB 2
#define DNS_TABLE_SIZE 4
#define DNS_MAX_SERVERS 2

#define LWIP_NETIF_LINK_CALLBACK 0
#define LWIP_NETIF_STATUS_CALLBACK 0
#define LWIP_NETIF_HOSTNAME 0 /* do not announce a name on the network */
#define LWIP_SINGLE_NETIF 1
#define LWIP_STATS 0
#define LWIP_NOASSERT 0

/* The host's own headers may already define htons() and friends. */
#define LWIP_DONT_PROVIDE_BYTEORDER_FUNCTIONS

/* Additions in Espressif's lwIP that we do not use. */
#define ESP_LWIP 0
#define ESP_DNS 0
#define ESP_LWIP_DHCP_FINE_TIMERS_ONDEMAND 0
#define ESP_LWIP_IGMP_TIMERS_ONDEMAND 0
#define ESP_LWIP_DNS_TIMERS_ONDEMAND 0
#define ESP_LWIP_MLD6_TIMERS_ONDEMAND 0

/* Every incoming IP packet passes deck_net_filter() first. */
#define LWIP_HOOK_FILENAME "deck_net_hook.h"
#define LWIP_HOOK_IP4_INPUT(p, inp) deck_net_filter(p, inp)

#endif /* DECK_LWIPOPTS_H */

/* The deck's outside network, on lwIP without an operating system.
 *
 * What gets in: ARP, DHCP answers, and packets for a UDP port or ping we have
 * open ourselves. Anything else addressed to us is dropped without a reply,
 * counted and logged (at most one line a minute).
 *
 * Shell:
 *   net                 state and address
 *   net on | off        use the network or ignore the cable (on after a reset)
 *   net lookup <name>   the address of a name
 *   net sync            ask for the internet time now
 *   ping <host> [count] */
#include "deck_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "deck.h"
#include "deck_port.h"

#include "lwip/dhcp.h"
#include "lwip/dns.h"
#include "lwip/etharp.h"
#include "lwip/icmp.h"
#include "lwip/inet_chksum.h"
#include "lwip/init.h"
#include "lwip/netif.h"
#include "lwip/prot/dhcp.h"
#include "lwip/raw.h"
#include "lwip/timeouts.h"
#include "lwip/udp.h"

#include "deck_net_hook.h"

#define NTP_HOST "pool.ntp.org"
#define NTP_PORT 123
#define NTP_LEN 48u
#define NTP_UNIX 2208988800u         /* 1900 to 1970 */
#define NTP_ANSWER_MS 4000u
#define NTP_RETRY_MS 30000u          /* doubles up to NTP_EVERY_MS */
#define NTP_EVERY_MS 3600000u
#define TIME_FLOOR 1767225600u       /* 2026-01-01: an earlier answer is wrong */
#define TIME_JUMP_S 10               /* worth a warning */
#define DHCP_SLOW_MS 15000u
#define BLOCK_LOG_MS 60000u
#define PING_DATA 32u
#define PING_EVERY_MS 1000u
#define PING_WAIT_MS 2000u
#define PING_MAX 20u
#define FRAMES_PER_TICK 8

static const deck_net_driver_t *drv;
static deck_net_status_t st;
static struct netif nif;
static uint8_t frame[DECK_NET_FRAME_MAX];
static uint32_t link_up_ms;
static bool dhcp_warned;
static uint32_t lease_addr; /* the address last logged */

static uint32_t block_log_ms;
static bool block_logged;

/* ------------------------------------------------------ lwIP's needs */

u32_t sys_now(void) { return deck_port_millis(); }

uint32_t deck_net_rand(void)
{
    uint32_t r;
    deck_port_random((uint8_t *)&r, sizeof r);
    return r;
}

void deck_net_assert(const char *msg)
{
    deck_log(DECK_LOG_ERROR, "NET", "%s", msg);
}

static err_t output(struct netif *n, struct pbuf *p)
{
    static uint8_t out[DECK_NET_FRAME_MAX];
    (void)n;
    if (p->tot_len > sizeof out || pbuf_copy_partial(p, out, p->tot_len, 0) != p->tot_len ||
        !drv->send(out, p->tot_len)) {
        st.tx_failed++;
        return ERR_IF;
    }
    st.tx++;
    return ERR_OK;
}

static err_t nif_init(struct netif *n)
{
    n->name[0] = 'e';
    n->name[1] = 'n';
    n->mtu = 1500;
    n->hwaddr_len = 6;
    memcpy(n->hwaddr, drv->mac, 6);
    n->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET;
    n->output = etharp_output;
    n->linkoutput = output;
    return ERR_OK;
}

/* -------------------------------------------------------- the filter */

static bool udp_port_open(uint16_t port)
{
    for (struct udp_pcb *u = udp_pcbs; u != NULL; u = u->next) {
        if (u->local_port == port) {
            return true;
        }
    }
    return false;
}

static void blocked(const char *what, unsigned port, const ip4_addr_t *from)
{
    uint32_t now = deck_port_millis();
    st.blocked++;
    if (block_logged && now - block_log_ms < BLOCK_LOG_MS) {
        return;
    }
    block_logged = true;
    block_log_ms = now;
    if (port != 0) {
        deck_log(DECK_LOG_WARN, "NET", "blocked %s port %u from %s", what, port, ip4addr_ntoa(from));
    } else {
        deck_log(DECK_LOG_WARN, "NET", "blocked %s from %s", what, ip4addr_ntoa(from));
    }
}

int deck_net_filter(struct pbuf *p, struct netif *inp)
{
    uint8_t h[24]; /* the packet as it came, not yet checked by lwIP */
    ip4_addr_t src, dst;
    if (pbuf_copy_partial(p, h, 20, 0) != 20 || (h[0] & 0x0F) < 5) {
        pbuf_free(p);
        return 1;
    }
    memcpy(&src, h + 12, 4);
    memcpy(&dst, h + 16, 4);
    unsigned hl = (h[0] & 0x0Fu) * 4u;
    bool fragment = ((h[6] & 0x3F) | h[7]) != 0;
    uint8_t t[4] = {0};
    bool have = pbuf_copy_partial(p, t, 4, (u16_t)hl) == 4;
    unsigned dport = (unsigned)t[2] << 8 | t[3];
    bool ours = !ip4_addr_isany_val(*netif_ip4_addr(inp)) && ip4_addr_eq(&dst, netif_ip4_addr(inp));
    const char *what = "traffic";
    unsigned port = 0;

    if (have && !fragment) {
        switch (h[9]) {
        case IP_PROTO_UDP:
            if (udp_port_open((uint16_t)dport)) {
                return 0;
            }
            what = "UDP";
            port = dport;
            break;
        case IP_PROTO_ICMP:
            if (ours && t[0] == ICMP_ER) {
                return 0;
            }
            what = t[0] == ICMP_ECHO ? "ping" : "ICMP";
            break;
        case IP_PROTO_TCP:
            what = "TCP";
            port = dport;
            break;
        default:
            break;
        }
    } else if (fragment) {
        what = "fragment";
    }
    if (ours) { /* the rest is the network's own chatter */
        blocked(what, port, &src);
    }
    pbuf_free(p);
    return 1;
}

/* ----------------------------------------------------- internet time */

static struct {
    struct udp_pcb *pcb;
    enum { NTP_IDLE, NTP_RESOLVING, NTP_WAITING } state;
    ip_addr_t server;
    uint8_t cookie[8]; /* sent as our clock; the answer must return it */
    uint32_t sent_ms, due_ms, retry_ms;
    bool say; /* asked for by `net sync` */
} ntp;

static void ntp_later(bool ok, const char *why)
{
    uint32_t now = deck_port_millis();
    ntp.state = NTP_IDLE;
    if (ok) {
        ntp.retry_ms = NTP_RETRY_MS;
        ntp.due_ms = now + NTP_EVERY_MS;
    } else {
        if (ntp.retry_ms == NTP_RETRY_MS || ntp.say) { /* once, not at every retry */
            deck_log(DECK_LOG_WARN, "TIME", "no internet time: %s", why);
        }
        ntp.due_ms = now + ntp.retry_ms;
        ntp.retry_ms = ntp.retry_ms * 2 > NTP_EVERY_MS ? NTP_EVERY_MS : ntp.retry_ms * 2;
    }
    if (ntp.say && !ok) {
        deck_printf("\r\nnet: no internet time: %s\r\n", why);
        deck_shell_prompt();
    }
    ntp.say = false;
}

static uint32_t be32(const uint8_t *b)
{
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}

static void ntp_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *from, u16_t port)
{
    (void)arg;
    (void)pcb;
    uint8_t b[NTP_LEN];
    bool whole = pbuf_copy_partial(p, b, sizeof b, 0) == sizeof b;
    pbuf_free(p);
    if (ntp.state != NTP_WAITING || !whole || port != NTP_PORT || !ip_addr_eq(from, &ntp.server) ||
        memcmp(b + 24, ntp.cookie, 8) != 0) {
        return; /* not the answer to our question: keep waiting */
    }
    uint32_t rtt = deck_port_millis() - ntp.sent_ms;
    uint32_t unix_s = be32(b + 40) - NTP_UNIX;
    uint32_t ms = (uint32_t)(((uint64_t)be32(b + 44) * 1000u) >> 32) + rtt / 2;
    if ((b[0] & 7) != 4 || (b[0] >> 6) == 3 || b[1] == 0 || b[1] > 15 || unix_s < TIME_FLOOR) {
        ntp_later(false, "bad answer");
        return;
    }
    unix_s += (ms + 500u) / 1000u;

    uint32_t had = unix_s;
    bool known = deck_time_get(&had, NULL);
    int32_t jump = (int32_t)(unix_s - had);
    deck_time_set_utc(unix_s);
    if (known && (jump > TIME_JUMP_S || jump < -TIME_JUMP_S)) {
        deck_log(DECK_LOG_WARN, "TIME", "internet time moved the clock %+ld s", (long)jump);
    } else if (!st.synced || ntp.say) {
        deck_log(DECK_LOG_INFO, "TIME", "set from %s", NTP_HOST);
    }
    st.synced = true;
    st.synced_ms = deck_port_millis();
    if (ntp.say) {
        char t[40];
        deck_time_format(t, sizeof t);
        deck_printf("\r\nnet: %s (answer in %lu ms)\r\n", t, (unsigned long)rtt);
        deck_shell_prompt();
    }
    ntp_later(true, NULL);
}

static void ntp_send(void)
{
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, NTP_LEN, PBUF_RAM);
    if (p == NULL) {
        ntp_later(false, "out of memory");
        return;
    }
    memset(p->payload, 0, NTP_LEN);
    deck_port_random(ntp.cookie, sizeof ntp.cookie);
    ((uint8_t *)p->payload)[0] = 0x23; /* version 4, client */
    memcpy((uint8_t *)p->payload + 40, ntp.cookie, 8);
    /* A fresh random local port for every question. */
    if (ntp.pcb != NULL) {
        udp_remove(ntp.pcb);
    }
    ntp.pcb = udp_new();
    err_t e = ntp.pcb == NULL ? ERR_MEM : ERR_USE;
    for (int i = 0; i < 4 && e == ERR_USE; i++) {
        e = udp_bind(ntp.pcb, IP_ADDR_ANY, (u16_t)(49152u + deck_net_rand() % 16384u));
    }
    if (e == ERR_OK) {
        udp_recv(ntp.pcb, ntp_recv, NULL);
        e = udp_sendto(ntp.pcb, p, &ntp.server, NTP_PORT);
    }
    pbuf_free(p);
    if (e != ERR_OK) {
        ntp_later(false, "cannot send");
        return;
    }
    ntp.sent_ms = deck_port_millis();
    ntp.state = NTP_WAITING;
}

static void ntp_found(const char *name, const ip_addr_t *a, void *arg)
{
    (void)name;
    (void)arg;
    if (ntp.state != NTP_RESOLVING) {
        return;
    }
    if (a == NULL) {
        ntp_later(false, "name lookup failed");
        return;
    }
    ntp.server = *a;
    ntp_send();
}

static void ntp_start(void)
{
    ntp.state = NTP_RESOLVING;
    ip_addr_t a;
    err_t e = dns_gethostbyname(NTP_HOST, &a, ntp_found, NULL);
    if (e == ERR_OK) {
        ntp_found(NTP_HOST, &a, NULL);
    } else if (e != ERR_INPROGRESS) {
        ntp_later(false, "name lookup failed");
    }
}

static void ntp_tick(uint32_t now)
{
    if (ntp.state == NTP_IDLE && (int32_t)(now - ntp.due_ms) >= 0) {
        ntp_start();
    } else if (ntp.state == NTP_WAITING && now - ntp.sent_ms >= NTP_ANSWER_MS) {
        ntp_later(false, "no answer");
    }
}

/* -------------------------------------------------------------- ping */

static struct {
    enum { PING_IDLE, PING_RESOLVING, PING_RUNNING } state;
    struct raw_pcb *pcb;
    ip_addr_t to;
    uint16_t id;
    unsigned count, sent, got;
    bool waiting;
    uint32_t sent_ms, sum_ms;
    uint8_t data[PING_DATA];
} ping;

static void ping_done(void)
{
    ping.state = PING_IDLE;
    if (ping.pcb != NULL) {
        raw_remove(ping.pcb);
        ping.pcb = NULL;
    }
    deck_printf("ping: %u sent, %u answered", ping.sent, ping.got);
    if (ping.got > 0) {
        deck_printf(", average %lu ms", (unsigned long)(ping.sum_ms / ping.got));
    }
    deck_puts("\r\n");
    deck_shell_prompt();
}

static u8_t ping_recv(void *arg, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *from)
{
    (void)arg;
    (void)pcb;
    uint8_t b[20 + 8 + PING_DATA];
    u16_t hl = ip_current_header_tot_len(); /* p still starts with the IP header */
    if (hl != 20 || p->tot_len < sizeof b || pbuf_copy_partial(p, b, sizeof b, 0) != sizeof b) {
        return 0;
    }
    const uint8_t *m = b + 20;
    if (m[0] != ICMP_ER || m[1] != 0 || !ip_addr_eq(from, &ping.to) ||
        ((unsigned)m[4] << 8 | m[5]) != ping.id) {
        return 0;
    }
    unsigned seq = (unsigned)m[6] << 8 | m[7];
    if (ping.waiting && seq == ping.sent && memcmp(m + 8, ping.data, PING_DATA) == 0) {
        uint32_t ms = deck_port_millis() - ping.sent_ms;
        ping.waiting = false;
        ping.got++;
        ping.sum_ms += ms;
        deck_printf("ping: %s answered in %lu ms\r\n", ipaddr_ntoa(from), (unsigned long)ms);
    }
    pbuf_free(p);
    return 1;
}

static void ping_send(void)
{
    struct pbuf *p = pbuf_alloc(PBUF_IP, 8 + PING_DATA, PBUF_RAM);
    ping.sent++;
    ping.sent_ms = deck_port_millis();
    ping.waiting = true;
    if (p == NULL) {
        return; /* shows as unanswered */
    }
    uint8_t *m = p->payload;
    memset(m, 0, 8);
    m[0] = ICMP_ECHO;
    m[4] = (uint8_t)(ping.id >> 8);
    m[5] = (uint8_t)ping.id;
    m[6] = (uint8_t)(ping.sent >> 8);
    m[7] = (uint8_t)ping.sent;
    deck_port_random(ping.data, PING_DATA);
    memcpy(m + 8, ping.data, PING_DATA);
    u16_t sum = inet_chksum(m, 8 + PING_DATA);
    memcpy(m + 2, &sum, 2);
    raw_sendto(ping.pcb, p, &ping.to);
    pbuf_free(p);
}

static void ping_begin(const ip_addr_t *a)
{
    ping.pcb = raw_new(IP_PROTO_ICMP);
    if (ping.pcb == NULL) {
        deck_puts("ping: out of memory\r\n");
        ping.state = PING_IDLE;
        return;
    }
    raw_recv(ping.pcb, ping_recv, NULL);
    raw_bind(ping.pcb, IP_ADDR_ANY);
    ping.to = *a;
    ping.id = (uint16_t)deck_net_rand();
    ping.state = PING_RUNNING;
    ping_send();
}

static void ping_found(const char *name, const ip_addr_t *a, void *arg)
{
    (void)arg;
    if (ping.state != PING_RESOLVING) {
        return;
    }
    if (a == NULL) {
        deck_printf("ping: cannot find %s\r\n", name);
        ping.state = PING_IDLE;
        deck_shell_prompt();
        return;
    }
    ping_begin(a);
}

static void ping_tick(uint32_t now)
{
    if (ping.state != PING_RUNNING) {
        return;
    }
    uint32_t t = now - ping.sent_ms;
    if (ping.waiting && t >= PING_WAIT_MS) {
        ping.waiting = false;
        deck_puts("ping: no answer\r\n");
    }
    if (!ping.waiting) {
        if (ping.sent >= ping.count) {
            ping_done();
        } else if (t >= PING_EVERY_MS) {
            ping_send();
        }
    }
}

/* ------------------------------------------------------- link and address */

static void addr_lost(void)
{
    st.have_addr = false;
    lease_addr = 0;
    ntp.state = NTP_IDLE;
    if (ping.state == PING_RUNNING) {
        ping_done();
    }
    ping.state = PING_IDLE;
}

static void cable(unsigned mbps)
{
    if (mbps != 0) {
        deck_log(DECK_LOG_INFO, "NET", "cable in, %u Mbit/s", mbps);
        link_up_ms = deck_port_millis();
        dhcp_warned = false;
        netif_set_link_up(&nif);
        if (dhcp_start(&nif) != ERR_OK) {
            deck_log(DECK_LOG_ERROR, "NET", "cannot start DHCP");
        }
    } else {
        deck_log(DECK_LOG_WARN, "NET", st.on ? "cable out" : "off");
        dhcp_release_and_stop(&nif);
        netif_set_link_down(&nif);
        netif_set_addr(&nif, IP4_ADDR_ANY4, IP4_ADDR_ANY4, IP4_ADDR_ANY4);
        addr_lost();
    }
    st.mbps = mbps;
}

static void address(uint32_t now)
{
    bool have = st.mbps != 0 && dhcp_supplied_address(&nif);
    uint32_t a = have ? ip4_addr_get_u32(netif_ip4_addr(&nif)) : 0;
    if (have && a != lease_addr) {
        char gw[16];
        snprintf(gw, sizeof gw, "%s", ip4addr_ntoa(netif_ip4_gw(&nif)));
        deck_log(DECK_LOG_INFO, "NET", "address %s", ip4addr_ntoa(netif_ip4_addr(&nif)));
        deck_log(DECK_LOG_INFO, "NET", "router %s", gw);
        lease_addr = a;
        st.have_addr = true;
        ntp.state = NTP_IDLE;
        ntp.retry_ms = NTP_RETRY_MS;
        ntp.due_ms = now;
    } else if (!have && st.have_addr) {
        deck_log(DECK_LOG_WARN, "NET", "address lost");
        addr_lost();
        link_up_ms = now;
        dhcp_warned = false;
    } else if (!have && st.mbps != 0 && !dhcp_warned && now - link_up_ms >= DHCP_SLOW_MS) {
        dhcp_warned = true;
        deck_log(DECK_LOG_WARN, "NET", "no address: DHCP is not answering");
    }
}

void deck_net_tick(void)
{
    if (drv == NULL) {
        return;
    }
    unsigned mbps = st.on ? drv->link() : 0;
    if (mbps != st.mbps) {
        if (st.mbps != 0 && mbps != 0) {
            cable(0); /* re-plugged into something else between two looks */
        }
        cable(mbps);
    }
    for (int i = 0; i < FRAMES_PER_TICK; i++) {
        size_t n = drv->recv(frame, sizeof frame);
        if (n == 0) {
            break;
        }
        if (st.mbps == 0) {
            continue; /* off: throw it away */
        }
        st.rx++;
        struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)n, PBUF_POOL);
        if (p != NULL) {
            pbuf_take(p, frame, (u16_t)n);
            if (nif.input(p, &nif) != ERR_OK) {
                pbuf_free(p);
            }
        }
    }
    sys_check_timeouts();
    uint32_t now = deck_port_millis();
    address(now);
    if (st.have_addr) {
        ntp_tick(now);
        ping_tick(now);
    }
}

void deck_net_enable(bool on) { st.on = on; }
const deck_net_status_t *deck_net_status(void) { return &st; }

/* ------------------------------------------------------------- shell */

static bool ready(const char *cmd)
{
    if (st.have_addr) {
        return true;
    }
    deck_printf("%s: %s\r\n", cmd, !st.on ? "the network is off (net on)" : st.mbps == 0 ? "no cable" : "no address yet");
    return false;
}

static void looked_up(const char *name, const ip_addr_t *a, void *arg)
{
    (void)arg;
    deck_printf("net: %s is %s\r\n", name, a != NULL ? ipaddr_ntoa(a) : "not found");
    deck_shell_prompt();
}

static void print_status(void)
{
    if (!st.on) {
        deck_puts("net: off (net on)\r\n");
        return;
    }
    if (st.mbps == 0) {
        deck_printf("net: %s, no cable\r\n", drv->name);
    } else {
        deck_printf("net: %s, %u Mbit/s, %s\r\n", drv->name, st.mbps, st.have_addr ? "up" : "waiting for an address");
    }
    if (st.have_addr) {
        deck_printf(" address %s", ip4addr_ntoa(netif_ip4_addr(&nif)));
        deck_printf(" mask %s\r\n", ip4addr_ntoa(netif_ip4_netmask(&nif)));
        deck_printf(" router %s", ip4addr_ntoa(netif_ip4_gw(&nif)));
        deck_printf(" dns %s\r\n", ipaddr_ntoa(dns_getserver(0)));
    }
    const uint8_t *m = drv->mac;
    deck_printf(" mac %02x:%02x:%02x:%02x:%02x:%02x\r\n", m[0], m[1], m[2], m[3], m[4], m[5]);
    if (st.synced) {
        deck_printf(" internet time set %lu min ago\r\n", (unsigned long)((deck_port_millis() - st.synced_ms) / 60000u));
    } else {
        deck_puts(" internet time not set\r\n");
    }
    deck_printf(" frames rx %lu tx %lu, not sent %lu, blocked %lu\r\n", (unsigned long)st.rx, (unsigned long)st.tx,
                (unsigned long)st.tx_failed, (unsigned long)st.blocked);
}

static void cmd_net(int argc, char **argv)
{
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        deck_net_enable(argv[1][1] == 'n');
        deck_printf("net: %s\r\n", st.on ? "on" : "off");
    } else if (argc == 3 && strcmp(argv[1], "lookup") == 0) {
        ip_addr_t a;
        if (ready("net")) {
            err_t e = dns_gethostbyname(argv[2], &a, looked_up, NULL);
            if (e == ERR_OK) {
                deck_printf("net: %s is %s\r\n", argv[2], ipaddr_ntoa(&a));
            } else if (e != ERR_INPROGRESS) {
                deck_puts("net: not a name I can look up\r\n");
            }
        }
    } else if (argc == 2 && strcmp(argv[1], "sync") == 0) {
        if (ready("net")) {
            ntp.say = true;
            if (ntp.state == NTP_IDLE) {
                ntp.due_ms = deck_port_millis();
            }
        }
    } else if (argc == 1) {
        print_status();
    } else {
        deck_puts("usage: net [on|off|lookup <name>|sync]\r\n");
    }
}

static void cmd_ping(int argc, char **argv)
{
    if (argc != 2 && argc != 3) {
        deck_puts("usage: ping <host> [count]\r\n");
        return;
    }
    if (ping.state != PING_IDLE) {
        deck_puts("ping: still busy with the last one\r\n");
        return;
    }
    if (!ready("ping")) {
        return;
    }
    int n = argc == 3 ? atoi(argv[2]) : 4;
    ping.count = n < 1 ? 1 : n > (int)PING_MAX ? PING_MAX : (unsigned)n;
    ping.sent = ping.got = 0;
    ping.sum_ms = 0;
    ping.waiting = false;
    ping.state = PING_RESOLVING;
    ip_addr_t a;
    err_t e = dns_gethostbyname(argv[1], &a, ping_found, NULL);
    if (e == ERR_OK) {
        ping_begin(&a);
    } else if (e != ERR_INPROGRESS) {
        deck_puts("ping: not a name or an address\r\n");
        ping.state = PING_IDLE;
    }
}

static const deck_cmd_t cmds[] = {
    {"net", "outside network: net [on|off|lookup <name>|sync]", cmd_net},
    {"ping", "ping <host> [count]", cmd_ping},
};

void deck_net_init(const deck_net_driver_t *d)
{
    drv = d;
    st.on = true;
    lwip_init();
    netif_add(&nif, IP4_ADDR_ANY4, IP4_ADDR_ANY4, IP4_ADDR_ANY4, NULL, nif_init, netif_input);
    netif_set_default(&nif);
    netif_set_up(&nif);
    deck_shell_register(cmds, sizeof cmds / sizeof cmds[0]);
}

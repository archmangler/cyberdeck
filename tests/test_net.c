/* Host test for net/deck_net.c: the real network code and lwIP, plugged into
 * a small fake network (DHCP, ARP, DNS, NTP, ping) on a fake clock. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "deck.h"
#include "deck_net.h"
#include "deck_port.h"

static int checks, failed;
#define CHECK(x) do { checks++; if (!(x)) { failed++; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)

/* ------------------------------------------------------ the fake board */

const deck_app_t *const deck_apps[] = {NULL};
static uint32_t clock_ms = 1000;
static char out[20000];
static size_t out_len;
const char *deck_port_board_name(void) { return "test"; }
uint32_t deck_port_cpu_hz(void) { return 0; }
uint32_t deck_port_millis(void) { return clock_ms; }
uint32_t deck_port_micros(void) { return clock_ms * 1000u; }
void deck_port_write(const char *s, size_t n)
{
    if (out_len + n < sizeof out) {
        memcpy(out + out_len, s, n);
        out_len += n;
        out[out_len] = '\0';
    }
}
int deck_port_getc(void) { return -1; }
unsigned deck_port_led_count(void) { return 0; }
void deck_port_led_set(unsigned i, bool on) { (void)i; (void)on; }
bool deck_port_led_get(unsigned i) { (void)i; return false; }
void deck_port_poll(void) { }
void deck_port_idle(void) { }
void deck_port_reboot(void) { }
bool deck_port_key_load(uint8_t k[32]) { (void)k; return false; }
bool deck_port_key_save(const uint8_t *k) { (void)k; return true; }
bool deck_port_console_local(void) { return true; }
bool deck_port_random(uint8_t *b, size_t n)
{
    static uint32_t x = 12345;
    while (n--) {
        x = x * 1103515245u + 12345u;
        *b++ = (uint8_t)(x >> 16);
    }
    return true;
}

/* ---------------------------------------------------- the fake network */

static const uint8_t MAC[6] = {2, 1, 2, 3, 4, 5}, RMAC[6] = {2, 9, 9, 9, 9, 9};
static const uint8_t ME[4] = {192, 168, 7, 50}, ROUTER[4] = {192, 168, 7, 1}, NTP[4] = {203, 0, 113, 5};
static unsigned mbps;
static bool dhcp_on = true, dns_on = true, ntp_on = true, ping_on = true;
static int ntp_evil; /* 1 wrong cookie, 2 wrong sender, 3 unsynchronised, 4 year 1970, 5 stratum 0 */
static uint32_t ntp_unix = 1798700000u;
#define NOW (ntp_unix + clock_ms / 1000u) /* the true time */
static uint8_t q[64][1600];
static size_t qlen[64];
static unsigned qh, qt;
static int n_dhcp, n_ntp, n_ping_req, n_sent, n_echo_reply;
static uint16_t ntp_port[8];

static void push(const uint8_t *f, size_t n)
{
    if (qh - qt < 64) {
        memcpy(q[qh % 64], f, n);
        qlen[qh % 64] = n;
        qh++;
    }
}

static uint16_t sum16(const uint8_t *p, size_t n, uint32_t s)
{
    for (size_t i = 0; i + 1 < n; i += 2) s += (uint32_t)p[i] << 8 | p[i + 1];
    if (n & 1) s += (uint32_t)p[n - 1] << 8;
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)~s;
}
static void p16(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static unsigned g16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }

static void ip_send(const uint8_t *src, const uint8_t *dst, uint8_t proto, const uint8_t *d, size_t n, unsigned frag)
{
    uint8_t f[1600] = {0};
    bool bc = dst[0] == 255;
    memset(f, 0xFF, 6);
    if (!bc) memcpy(f, MAC, 6);
    memcpy(f + 6, RMAC, 6);
    f[12] = 8;
    uint8_t *ip = f + 14;
    ip[0] = 0x45;
    p16(ip + 2, (unsigned)(20 + n));
    p16(ip + 6, frag);
    ip[8] = 64;
    ip[9] = proto;
    memcpy(ip + 12, src, 4);
    memcpy(ip + 16, dst, 4);
    p16(ip + 10, sum16(ip, 20, 0));
    memcpy(ip + 20, d, n);
    size_t len = 34 + n;
    push(f, len < 60 ? 60 : len);
}

static void udp_send(const uint8_t *src, unsigned sp, const uint8_t *dst, unsigned dp, const uint8_t *d, size_t n)
{
    uint8_t u[1500] = {0}, ps[12];
    p16(u, sp);
    p16(u + 2, dp);
    p16(u + 4, (unsigned)(8 + n));
    memcpy(u + 8, d, n);
    memcpy(ps, src, 4);
    memcpy(ps + 4, dst, 4);
    ps[8] = 0;
    ps[9] = 17;
    p16(ps + 10, (unsigned)(8 + n));
    p16(u + 6, sum16(u, 8 + n, (uint32_t)(uint16_t)~sum16(ps, 12, 0)));
    ip_send(src, dst, 17, u, 8 + n, 0);
}

static void on_dhcp(const uint8_t *b, size_t n)
{
    n_dhcp++;
    if (!dhcp_on || n < 243) return;
    uint8_t r[300] = {0}, type = b[242];
    if (type != 1 && type != 3) return;
    r[0] = 2; r[1] = 1; r[2] = 6;
    memcpy(r + 4, b + 4, 4);
    memcpy(r + 16, ME, 4);
    memcpy(r + 28, b + 28, 16);
    memcpy(r + 236, b + 236, 4);
    uint8_t *o = r + 240;
    *o++ = 53; *o++ = 1; *o++ = type == 1 ? 2 : 5;
    *o++ = 54; *o++ = 4; memcpy(o, ROUTER, 4); o += 4;
    *o++ = 51; *o++ = 4; p16(o, 0); p16(o + 2, 7200); o += 4;
    *o++ = 1; *o++ = 4; *o++ = 255; *o++ = 255; *o++ = 255; *o++ = 0;
    *o++ = 3; *o++ = 4; memcpy(o, ROUTER, 4); o += 4;
    *o++ = 6; *o++ = 4; memcpy(o, ROUTER, 4); o += 4;
    *o++ = 255;
    static const uint8_t BC[4] = {255, 255, 255, 255};
    udp_send(ROUTER, 67, BC, 68, r, sizeof r);
}

static void on_dns(const uint8_t *b, size_t n, unsigned port)
{
    if (!dns_on || n > 200) return;
    uint8_t r[300];
    memcpy(r, b, n);
    bool nope = memmem(b, n, "missing", 7) != NULL;
    r[2] = 0x81;
    r[3] = nope ? 0x83 : 0x80;
    p16(r + 6, nope ? 0 : 1);
    if (!nope) {
        static const uint8_t a[12] = {0xC0, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4};
        memcpy(r + n, a, 12);
        memcpy(r + n + 12, NTP, 4);
        n += 16;
    }
    udp_send(ROUTER, 53, ME, port, r, n);
}

static void on_ntp(const uint8_t *b, unsigned port)
{
    ntp_port[n_ntp++ % 8] = (uint16_t)port;
    if (!ntp_on) return;
    uint8_t r[48] = {0};
    r[0] = ntp_evil == 3 ? 0xE4 : 0x24;
    r[1] = ntp_evil == 5 ? 0 : 2;
    memcpy(r + 24, b + 40, 8);
    if (ntp_evil == 1) r[24] ^= 1;
    uint32_t s = (ntp_evil == 4 ? 1000u : NOW) + 2208988800u;
    p16(r + 40, s >> 16);
    p16(r + 42, s & 0xFFFF);
    udp_send(ntp_evil == 2 ? ROUTER : NTP, 123, ME, port, r, 48);
}

static bool drv_send(const uint8_t *f, size_t n)
{
    if (mbps == 0) return false;
    n_sent++;
    if (f[12] == 8 && f[13] == 6) { /* ARP: we are everyone but the deck */
        if (g16(f + 20) == 1 && memcmp(f + 38, ME, 4) != 0) {
            uint8_t r[60] = {0};
            memcpy(r, MAC, 6);
            memcpy(r + 6, RMAC, 6);
            memcpy(r + 12, f + 12, 8);
            p16(r + 20, 2);
            memcpy(r + 22, RMAC, 6);
            memcpy(r + 28, f + 38, 4);
            memcpy(r + 32, f + 22, 10);
            push(r, 60);
        }
        return true;
    }
    const uint8_t *ip = f + 14, *l4 = ip + 20;
    (void)n;
    if (ip[9] == 17) {
        size_t dn = g16(l4 + 4) - 8;
        unsigned sp = g16(l4), dp = g16(l4 + 2);
        if (dp == 67) on_dhcp(l4 + 8, dn);
        else if (dp == 53) on_dns(l4 + 8, dn, sp);
        else if (dp == 123) on_ntp(l4 + 8, sp);
    } else if (ip[9] == 1 && l4[0] == 8) {
        n_ping_req++;
        CHECK(sum16(l4, g16(ip + 2) - 20, 0) == 0);
        if (ping_on) {
            uint8_t r[200];
            size_t dn = g16(ip + 2) - 20;
            memcpy(r, l4, dn);
            r[0] = 0;
            p16(r + 2, 0);
            p16(r + 2, sum16(r, dn, 0));
            ip_send(ip + 16, ME, 1, r, dn, 0);
        }
    } else if (ip[9] == 1 && l4[0] == 0) {
        n_echo_reply++;
    }
    return true;
}
static size_t drv_recv(uint8_t *f, size_t max)
{
    if (qh == qt) return 0;
    size_t n = qlen[qt % 64];
    if (n > max) n = max;
    memcpy(f, q[qt % 64], n);
    qt++;
    return n;
}
static unsigned drv_link(void) { return mbps; }
static const deck_net_driver_t DRV = {"ethernet", {2, 1, 2, 3, 4, 5}, drv_send, drv_recv, drv_link};

/* ------------------------------------------------------------- helpers */

static void run(uint32_t ms)
{
    for (uint32_t end = clock_ms + ms; (int32_t)(end - clock_ms) > 0; clock_ms += 5) deck_net_tick();
}
static const char *cmd(const char *s)
{
    char line[96];
    out_len = 0;
    out[0] = '\0';
    snprintf(line, sizeof line, "%s", s);
    deck_shell_exec(line);
    return out;
}
static int logged(const char *s)
{
    int n = 0;
    for (uint32_t i = deck_log_first(); i < deck_log_total(); i++) {
        const deck_log_entry_t *e = deck_log_get(i);
        n += e != NULL && strstr(e->text, s) != NULL;
    }
    return n;
}

int main(void)
{
    const deck_net_status_t *st = deck_net_status();
    uint32_t t;
    int16_t tz;
    deck_time_init();
    deck_net_init(&DRV);

    /* no cable */
    run(2000);
    CHECK(n_sent == 0 && !st->have_addr);
    CHECK(strstr(cmd("net"), "no cable") != NULL);
    CHECK(strstr(cmd("ping 192.168.7.1"), "no cable") != NULL);

    /* cable, but nobody hands out addresses */
    dhcp_on = false;
    mbps = 100;
    run(20000);
    CHECK(n_dhcp > 1 && !st->have_addr);
    CHECK(logged("cable in, 100 Mbit/s") == 1 && logged("DHCP is not answering") == 1);
    CHECK(strstr(cmd("net"), "waiting for an address") != NULL);
    CHECK(strstr(cmd("net sync"), "no address yet") != NULL);

    /* the router wakes up; the link peer's clock is already known, UTC+7 */
    deck_time_set(NOW + 3, 420, false);
    dhcp_on = true;
    run(70000);
    CHECK(st->have_addr && logged("address 192.168.7.50") == 1 && logged("router 192.168.7.1") == 1);
    CHECK(st->synced && logged("set from pool.ntp.org") == 1);
    CHECK(deck_time_authoritative());
    CHECK(deck_time_get(&t, &tz) && tz == 420 && t - NOW + 1 <= 2);
    const char *o = cmd("net");
    CHECK(strstr(o, "address 192.168.7.50 mask 255.255.255.0") && strstr(o, "router 192.168.7.1 dns 192.168.7.1"));
    CHECK(strstr(o, "02:01:02:03:04:05") != NULL);
    CHECK(st->blocked == 0);

    /* lookup */
    cmd("net lookup example.org");
    run(100);
    CHECK(strstr(out, "example.org is 203.0.113.5") != NULL);
    cmd("net lookup missing.example");
    run(10000);
    CHECK(strstr(out, "missing.example is not found") != NULL);

    /* ping by address and by name, answered and not */
    cmd("ping 192.168.7.1");
    run(6000);
    CHECK(strstr(out, "4 sent, 4 answered") != NULL && n_ping_req == 4);
    cmd("ping example.org 2");
    CHECK(strstr(out, "sent") == NULL);
    run(3000);
    CHECK(strstr(out, "203.0.113.5 answered") && strstr(out, "2 sent, 2 answered"));
    ping_on = false;
    cmd("ping 192.168.7.9 2");
    run(500);
    out_len = 0;
    char again[] = "ping 192.168.7.1";
    deck_shell_exec(again);
    CHECK(strstr(out, "still busy") != NULL);
    run(6000);
    CHECK(strstr(out, "no answer") && strstr(out, "2 sent, 0 answered"));
    cmd("ping missing.example");
    run(10000);
    CHECK(strstr(out, "cannot find missing.example") != NULL);
    ping_on = true;
    cmd("ping 192.168.7.1 9999");
    run(30000);
    CHECK(strstr(out, "20 sent, 20 answered") != NULL);

    /* an answer nobody asked for, and a stray one while a ping waits */
    uint8_t er[40] = {0};
    p16(er + 2, sum16(er, 40, 0));
    ip_send(ROUTER, ME, 1, er, 40, 0);
    out_len = 0; out[0] = '\0';
    run(100);
    CHECK(strstr(out, "answered") == NULL);

    /* what must not get in, and must get no reply */
    CHECK(st->blocked == 0);
    int before = n_sent;
    uint8_t x[40] = {0};
    static const uint8_t EVIL[4] = {192, 168, 7, 66}, BCAST[4] = {255, 255, 255, 255};
    p16(x, 5555); p16(x + 2, 22); x[12] = 0x50; x[13] = 2;
    ip_send(EVIL, ME, 6, x, 20, 0);                  /* TCP SYN to 22 */
    run(50);
    CHECK(st->blocked == 1 && logged("blocked TCP port 22 from 192.168.7.66") == 1);
    udp_send(EVIL, 999, ME, 161, x, 20);             /* UDP to a closed port */
    uint8_t e8[40] = {8};
    p16(e8 + 2, sum16(e8, 40, 0));
    ip_send(EVIL, ME, 1, e8, 40, 0);                 /* ping */
    ip_send(EVIL, ME, 17, x, 40, 0x2000);            /* first fragment */
    ip_send(EVIL, ME, 47, x, 40, 0);                 /* some other protocol */
    uint8_t rd[40] = {5, 1};                         /* ICMP redirect */
    p16(rd + 2, sum16(rd, 40, 0));
    ip_send(EVIL, ME, 1, rd, 40, 0);
    run(200);
    CHECK(st->blocked == 6 && n_sent == before && n_echo_reply == 0);
    CHECK(logged("blocked") == 1); /* one line a minute */
    udp_send(EVIL, 137, BCAST, 137, x, 20);
    run(100);
    CHECK(st->blocked == 6); /* chatter is not an attack */
    run(60000);
    ip_send(EVIL, ME, 1, e8, 40, 0);
    run(100);
    CHECK(logged("blocked ping from 192.168.7.66") == 1);

    /* garbage: every length, random contents, then still working */
    for (int i = 0; i < 20000; i++) {
        uint8_t g[1600];
        size_t n = (size_t)(rand() % 200) + (i % 50 == 0 ? 1300 : 1);
        for (size_t k = 0; k < n; k++) g[k] = (uint8_t)rand();
        if (n > 40 && i % 4) {
            memcpy(g, MAC, 6);
            g[12] = 8;
            g[13] = i % 8 == 1 ? 6 : 0;
            if (i % 2) { g[14] = (uint8_t)(0x45 + (i % 3 == 0 ? rand() % 10 : 0)); memcpy(g + 30, ME, 4); g[23] = (uint8_t)(i % 3 ? 17 : 1);
                p16(g + 16, (unsigned)(n - 14)); p16(g + 24, 0); p16(g + 24, sum16(g + 14, (size_t)(g[14] & 15) * 4 <= n - 14 ? (size_t)(g[14] & 15) * 4 : 20, 0)); }
        }
        push(g, n);
        if (i % 6 == 5) deck_net_tick();
    }
    run(120000);
    cmd("ping 192.168.7.1 1");
    run(3000);
    CHECK(strstr(out, "1 sent, 1 answered") != NULL);

    /* forged or useless time answers never move the clock */
    for (ntp_evil = 1; ntp_evil <= 5; ntp_evil++) {
        uint32_t t0, t1;
        ntp_unix += 1000000;
        deck_time_get(&t0, NULL);
        cmd("net sync");
        run(8000);
        deck_time_get(&t1, NULL);
        CHECK(t1 - t0 <= 9);
        CHECK(strstr(out, ntp_evil <= 2 ? "no answer" : "bad answer") != NULL);
    }
    ntp_evil = 0;
    CHECK(ntp_port[0] != ntp_port[1] && ntp_port[1] != ntp_port[2] && ntp_port[2] != ntp_port[3]);

    /* a real answer far from our clock: taken, with a warning; zone kept */
    cmd("net sync");
    run(2000);
    CHECK(strstr(out, "answer in") != NULL && logged("internet time moved the clock +") == 1);
    CHECK(deck_time_get(&t, &tz) && tz == 420 && t - NOW + 1 <= 2);
    int asked = n_ntp;
    run(3500000);
    CHECK(n_ntp == asked); /* hourly, not more */
    run(200000);
    CHECK(n_ntp == asked + 1);

    /* no answers: asks ever less often */
    ntp_on = false;
    cmd("net sync");
    run(1000);
    asked = n_ntp;
    run(3600000);
    CHECK(n_ntp - asked >= 3 && n_ntp - asked <= 8);
    ntp_on = true;

    /* out and in again; pull it during a ping */
    cmd("ping 192.168.7.1 10");
    run(2500);
    mbps = 0;
    run(500);
    CHECK(!st->have_addr && logged("cable out") == 1 && strstr(out, "sent") != NULL);
    mbps = 10;
    run(10000);
    CHECK(st->have_addr && logged("cable in, 10 Mbit/s") == 1);

    /* off means silent, both ways */
    cmd("net off");
    run(100);
    CHECK(!st->have_addr && strstr(cmd("net"), "off") != NULL);
    before = n_sent;
    uint32_t rx = st->rx;
    ip_send(EVIL, ME, 1, e8, 40, 0);
    run(60000);
    CHECK(n_sent == before && st->rx == rx);
    CHECK(strstr(cmd("ping 192.168.7.1"), "net on") != NULL);
    cmd("net on");
    run(10000);
    CHECK(st->have_addr);

    printf("%d network checks, %d failed\n", checks, failed);
    return failed != 0;
}

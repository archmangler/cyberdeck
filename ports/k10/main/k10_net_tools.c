/* Network diagnostics for the K10 shell:
 *   net                      IP, gateway, DNS server, signal
 *   nslookup <host>          DNS lookup
 *   ping <host> [count]      ICMP echo, default 4
 *   traceroute <host>        hops to <host>, up to 20
 * They run in the foreground (the deck pauses while they wait for replies,
 * one second per probe at most). Run them from the USB console or over the
 * deck link (link run ping 1.1.1.1). */
#include <stdlib.h>
#include <string.h>

#include "esp_netif.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "lwip/inet_chksum.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include "deck.h"
#include "deck_port.h"
#include "k10_board.h"

#define PROBE_TIMEOUT_MS 1000
#define MAX_HOPS 20

static bool resolve(const char *host, struct in_addr *out)
{
    if (inet_aton(host, out)) {
        return true;
    }
    struct addrinfo hints = {.ai_family = AF_INET}, *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || res == NULL) {
        return false;
    }
    *out = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return true;
}

static bool need_wifi(void)
{
    if (!k10_wifi_connected()) {
        deck_puts("not on Wi-Fi (wifi join <name> <pass>)\r\n");
        return false;
    }
    return true;
}

/* One ICMP echo with the given TTL. Returns the reply type: 0 = echo reply
 * from the target, 11 = time exceeded from a router on the way, -1 = no
 * answer. *from gets the replying address, *rtt_ms the round trip. */
static int probe(int fd, struct in_addr dst, uint16_t id, uint16_t seq, int ttl, struct in_addr *from, uint32_t *rtt_ms)
{
    setsockopt(fd, IPPROTO_IP, IP_TTL, &ttl, sizeof ttl);
    uint8_t pkt[8 + 32] = {8, 0}; /* echo request */
    pkt[4] = (uint8_t)(id >> 8);
    pkt[5] = (uint8_t)id;
    pkt[6] = (uint8_t)(seq >> 8);
    pkt[7] = (uint8_t)seq;
    for (size_t i = 8; i < sizeof pkt; i++) {
        pkt[i] = (uint8_t)i;
    }
    uint16_t sum = inet_chksum(pkt, sizeof pkt);
    memcpy(pkt + 2, &sum, 2);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_addr = dst};
    uint32_t t0 = deck_port_millis();
    if (sendto(fd, pkt, sizeof pkt, 0, (struct sockaddr *)&to, sizeof to) < 0) {
        return -1;
    }
    for (;;) {
        uint32_t waited = deck_port_millis() - t0;
        if (waited >= PROBE_TIMEOUT_MS) {
            return -1;
        }
        struct timeval tv = {.tv_sec = 0, .tv_usec = (PROBE_TIMEOUT_MS - waited) * 1000};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        uint8_t buf[128];
        struct sockaddr_in src;
        socklen_t sl = sizeof src;
        int n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&src, &sl);
        if (n <= 0) {
            return -1;
        }
        int ihl = (buf[0] & 0x0F) * 4;
        if (n < ihl + 8) {
            continue;
        }
        const uint8_t *icmp = buf + ihl;
        const uint8_t *ours = NULL;
        if (icmp[0] == 0) {
            ours = icmp; /* echo reply: id/seq in its own header */
        } else if (icmp[0] == 11 && n >= ihl + 8 + 20 + 8) {
            const uint8_t *inner_ip = icmp + 8; /* time exceeded quotes our packet */
            ours = inner_ip + (inner_ip[0] & 0x0F) * 4;
            if (ours + 8 > buf + n) {
                continue;
            }
        } else {
            continue;
        }
        if (ours[4] != (uint8_t)(id >> 8) || ours[5] != (uint8_t)id || ours[6] != (uint8_t)(seq >> 8) ||
            ours[7] != (uint8_t)seq) {
            continue; /* someone else's reply */
        }
        *from = src.sin_addr;
        *rtt_ms = deck_port_millis() - t0;
        return icmp[0];
    }
}

static int open_icmp(void)
{
    int fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (fd < 0) {
        deck_puts("can't open an ICMP socket\r\n");
    }
    return fd;
}

static void cmd_ping(int argc, char **argv)
{
    if (argc < 2) {
        deck_puts("usage: ping <host> [count]\r\n");
        return;
    }
    struct in_addr dst;
    if (!need_wifi()) {
        return;
    }
    if (!resolve(argv[1], &dst)) {
        deck_printf("can't resolve %s\r\n", argv[1]);
        return;
    }
    int count = argc > 2 ? atoi(argv[2]) : 4;
    count = count < 1 ? 1 : (count > 20 ? 20 : count);
    int fd = open_icmp();
    if (fd < 0) {
        return;
    }
    deck_printf("PING %s (%s)\r\n", argv[1], inet_ntoa(dst));
    uint16_t id = (uint16_t)esp_random();
    int got = 0;
    uint32_t total = 0, best = UINT32_MAX, worst = 0;
    for (int i = 0; i < count; i++) {
        struct in_addr from;
        uint32_t rtt;
        uint32_t t0 = deck_port_millis();
        if (probe(fd, dst, id, (uint16_t)i, 64, &from, &rtt) == 0) {
            got++;
            total += rtt;
            best = rtt < best ? rtt : best;
            worst = rtt > worst ? rtt : worst;
            deck_printf(" reply from %s: seq %d, %lu ms\r\n", inet_ntoa(from), i, (unsigned long)rtt);
        } else {
            deck_printf(" seq %d: no reply\r\n", i);
        }
        k10_screen_refresh();
        while (i + 1 < count && deck_port_millis() - t0 < 1000) {
            vTaskDelay(pdMS_TO_TICKS(10)); /* one probe a second */
        }
    }
    close(fd);
    deck_printf("%d sent, %d received", count, got);
    if (got > 0) {
        deck_printf(", %lu/%lu/%lu ms min/avg/max", (unsigned long)best, (unsigned long)(total / got),
                    (unsigned long)worst);
    }
    deck_puts("\r\n");
}

static void cmd_traceroute(int argc, char **argv)
{
    if (argc != 2) {
        deck_puts("usage: traceroute <host>\r\n");
        return;
    }
    struct in_addr dst;
    if (!need_wifi()) {
        return;
    }
    if (!resolve(argv[1], &dst)) {
        deck_printf("can't resolve %s\r\n", argv[1]);
        return;
    }
    int fd = open_icmp();
    if (fd < 0) {
        return;
    }
    deck_printf("traceroute to %s (%s)\r\n", argv[1], inet_ntoa(dst));
    uint16_t id = (uint16_t)esp_random();
    for (int ttl = 1; ttl <= MAX_HOPS; ttl++) {
        struct in_addr from;
        uint32_t rtt;
        int r = probe(fd, dst, id, (uint16_t)ttl, ttl, &from, &rtt);
        if (r < 0) {
            deck_printf("%2d  *\r\n", ttl);
        } else {
            deck_printf("%2d  %-15s %lu ms\r\n", ttl, inet_ntoa(from), (unsigned long)rtt);
        }
        k10_screen_refresh();
        if (r == 0) {
            break; /* reached the target */
        }
    }
    close(fd);
}

static void cmd_nslookup(int argc, char **argv)
{
    if (argc != 2) {
        deck_puts("usage: nslookup <host>\r\n");
        return;
    }
    if (!need_wifi()) {
        return;
    }
    struct addrinfo hints = {.ai_family = AF_INET}, *res = NULL;
    if (getaddrinfo(argv[1], NULL, &hints, &res) != 0 || res == NULL) {
        deck_printf("%s: not found\r\n", argv[1]);
        return;
    }
    for (struct addrinfo *a = res; a != NULL; a = a->ai_next) {
        deck_printf("%s: %s\r\n", argv[1], inet_ntoa(((struct sockaddr_in *)a->ai_addr)->sin_addr));
    }
    freeaddrinfo(res);
}

static void cmd_net(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    if (!k10_wifi_connected() || sta == NULL || esp_netif_get_ip_info(sta, &ip) != ESP_OK) {
        deck_puts("not on Wi-Fi\r\n");
        return;
    }
    esp_netif_dns_info_t dns;
    esp_netif_get_dns_info(sta, ESP_NETIF_DNS_MAIN, &dns);
    wifi_ap_record_t ap;
    esp_wifi_sta_get_ap_info(&ap);
    deck_printf("ip      " IPSTR "\r\nmask    " IPSTR "\r\ngateway " IPSTR "\r\n", IP2STR(&ip.ip), IP2STR(&ip.netmask),
                IP2STR(&ip.gw));
    deck_printf("dns     " IPSTR "\r\nsignal  %d dBm, ch %u\r\n", IP2STR(&dns.ip.u_addr.ip4), ap.rssi, ap.primary);
    deck_puts("check: ping <gateway>, then ping 1.1.1.1,\r\n then nslookup example.com\r\n");
}

static const deck_cmd_t net_cmds[] = {
    {"net", "IP, gateway, DNS, signal", cmd_net},
    {"ping", "ping <host> [count]", cmd_ping},
    {"traceroute", "traceroute <host>", cmd_traceroute},
    {"nslookup", "nslookup <host>", cmd_nslookup},
};

void k10_net_tools_init(void) { deck_shell_register(net_cmds, sizeof net_cmds / sizeof net_cmds[0]); }

/* wifi: join a network, see the link, and reach the DeckOS shell over the
 * network with telnet.
 *   A: scan   B: status   hold A: home
 * Shell:
 *   wifi                      status
 *   wifi scan                 list networks nearby
 *   wifi join <ssid> [pass]   join and remember (use "quotes" for spaces)
 *   wifi off                  disconnect and forget
 *   telnet [on|off]           shell on TCP port 23, password login (remembered; off by default)
 *
 * The network name and password are kept only in the K10's own flash (NVS).
 * Telnet needs the deck password (passwd) but is not encrypted: someone
 * watching the network could read it. Use it on a network you trust. */
#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "deck.h"
#include "deck_port.h"
#include "k10_board.h"

#define TELNET_PORT 23
#define RX_RING 128

static esp_netif_t *sta;
static bool wifi_up, want_connect, telnet_on;
static volatile bool connected, announce; /* set from the Wi-Fi event task */
static int listen_fd = -1, client_fd = -1;
static uint8_t rx[RX_RING];
static unsigned rx_head, rx_tail;
static enum { T_DATA, T_IAC, T_OPT, T_SB, T_SB_IAC } tstate;

/* Telnet login: a client must give the deck password (passwd) first. */
#define LOGIN_TRIES 3
#define LOGIN_LOCKOUT_MS 2000u
static bool authed;
static char pw_buf[64];
static size_t pw_len;
static int tries;
static uint32_t locked_until;

/* ------------------------------------------------------------ Wi-Fi */

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START && want_connect) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        connected = false;
        if (want_connect) {
            esp_wifi_connect(); /* keep retrying in the background */
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        connected = true;
        announce = true; /* printed from the main loop: the console is not thread-safe */
    }
}

static bool wifi_start(void)
{
    if (wifi_up) {
        return true;
    }
    if (esp_netif_init() != ESP_OK) { /* NVS is set up in app_main */
        return false;
    }
    esp_event_loop_create_default();
    sta = esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&cfg) != ESP_OK) {
        return false;
    }
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
    esp_wifi_set_storage(WIFI_STORAGE_FLASH); /* join remembers the network */
    esp_wifi_set_mode(WIFI_MODE_STA);

    wifi_config_t saved = {0};
    want_connect = esp_wifi_get_config(WIFI_IF_STA, &saved) == ESP_OK && saved.sta.ssid[0] != '\0';
    wifi_up = esp_wifi_start() == ESP_OK;

    nvs_handle_t h;
    uint8_t t = 0;
    if (nvs_open("deck", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "telnet", &t);
        nvs_close(h);
    }
    telnet_on = t != 0;
    return wifi_up;
}

static void print_status(void)
{
    if (!wifi_up) {
        deck_puts("wifi: not started\r\n");
        return;
    }
    wifi_config_t c = {0};
    esp_wifi_get_config(WIFI_IF_STA, &c);
    if (c.sta.ssid[0] == '\0') {
        deck_puts("wifi: no network saved. wifi scan, then wifi join <name> <password>\r\n");
    } else if (!connected) {
        deck_printf("wifi: joining %s ...\r\n", (const char *)c.sta.ssid);
    } else {
        wifi_ap_record_t ap;
        esp_netif_ip_info_t ip;
        esp_wifi_sta_get_ap_info(&ap);
        esp_netif_get_ip_info(sta, &ip);
        deck_printf("wifi: %s  ch %u  %d dBm\r\n ip " IPSTR "\r\n", (const char *)ap.ssid, ap.primary,
                    ap.rssi, IP2STR(&ip.ip));
    }
    deck_printf(" telnet %s%s\r\n", telnet_on ? "on, port 23" : "off",
                client_fd >= 0 ? (authed ? " (client logged in)" : " (client at login)") : "");
}

static const char *auth_name(wifi_auth_mode_t a)
{
    return a == WIFI_AUTH_OPEN ? "open" : (a == WIFI_AUTH_WEP ? "wep" : "wpa");
}

static void scan(void)
{
    if (!wifi_start()) {
        deck_puts("wifi: start failed\r\n");
        return;
    }
    deck_puts("scanning...\r\n");
    wifi_scan_config_t sc = {.show_hidden = false};
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) {
        deck_puts("scan failed (busy joining? try again)\r\n");
        return;
    }
    uint16_t n = 12;
    wifi_ap_record_t recs[12];
    esp_wifi_scan_get_ap_records(&n, recs);
    for (uint16_t i = 0; i < n; i++) {
        deck_printf("%4d %-4s %.20s\r\n", recs[i].rssi, auth_name(recs[i].authmode), (const char *)recs[i].ssid);
    }
    if (n == 0) {
        deck_puts("no networks found\r\n");
    }
}

static void join(const char *ssid, const char *pass)
{
    if (!wifi_start()) {
        return;
    }
    wifi_config_t c = {0};
    strncpy((char *)c.sta.ssid, ssid, sizeof c.sta.ssid - 1);
    if (pass != NULL) {
        strncpy((char *)c.sta.password, pass, sizeof c.sta.password - 1);
    }
    c.sta.threshold.authmode = pass != NULL ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    want_connect = false;
    esp_wifi_disconnect();
    esp_wifi_set_config(WIFI_IF_STA, &c);
    want_connect = true;
    esp_wifi_connect();
    deck_printf("wifi: joining %s (saved)\r\n", ssid);
}

/* ----------------------------------------------------------- telnet */

static void telnet_close_all(void)
{
    if (client_fd >= 0) {
        close(client_fd);
        client_fd = -1;
    }
    if (listen_fd >= 0) {
        close(listen_fd);
        listen_fd = -1;
    }
}

static void telnet_listen(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        return;
    }
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(TELNET_PORT), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0 || listen(fd, 1) != 0) {
        close(fd);
        return;
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    listen_fd = fd;
}

static void rx_put(uint8_t c)
{
    unsigned next = (rx_head + 1) % RX_RING;
    if (next != rx_tail) {
        rx[rx_head] = c;
        rx_head = next;
    }
}

static void client_send(const char *s)
{
    if (client_fd >= 0) {
        send(client_fd, s, strlen(s), MSG_DONTWAIT);
    }
}

static void drop_client(const char *why)
{
    if (client_fd >= 0) {
        close(client_fd);
        client_fd = -1;
    }
    authed = false;
    deck_printf("telnet: %s\r\n", why);
}

/* A character typed before login: collect the password, don't echo it. */
static void login_char(uint8_t c)
{
    if ((int32_t)(deck_port_millis() - locked_until) < 0) {
        return; /* after a wrong password: ignore input for a moment */
    }
    if (c == '\r' || c == '\n') {
        if (pw_len == 0) {
            return;
        }
        pw_buf[pw_len] = '\0';
        bool ok = k10_pw_check(pw_buf);
        memset(pw_buf, 0, sizeof pw_buf);
        pw_len = 0;
        if (ok) {
            authed = true;
            client_send("\r\nwelcome to DeckOS\r\n");
            deck_puts("\r\ntelnet: client logged in\r\n");
            deck_shell_prompt();
        } else if (++tries >= LOGIN_TRIES) {
            client_send("\r\nwrong password, bye\r\n");
            drop_client("client failed to log in, disconnected");
        } else {
            locked_until = deck_port_millis() + LOGIN_LOCKOUT_MS;
            client_send("\r\nwrong password\r\npassword: ");
        }
    } else if ((c == 8 || c == 127) && pw_len > 0) {
        pw_len--;
    } else if (c >= 32 && pw_len < sizeof pw_buf - 1) {
        pw_buf[pw_len++] = (char)c;
    }
}

/* Strip telnet negotiation (IAC ...) and the NUL that follows a CR. */
static void telnet_byte(uint8_t c)
{
    switch (tstate) {
    case T_DATA:
        if (c == 255) {
            tstate = T_IAC;
        } else if (c != 0) {
            if (authed) {
                rx_put(c);
            } else {
                login_char(c);
            }
        }
        break;
    case T_IAC:
        tstate = (c >= 251 && c <= 254) ? T_OPT : (c == 250 ? T_SB : T_DATA);
        if (c == 255) {
            rx_put(c);
        }
        break;
    case T_OPT:
        tstate = T_DATA;
        break;
    case T_SB:
        if (c == 255) {
            tstate = T_SB_IAC;
        }
        break;
    case T_SB_IAC:
        tstate = c == 240 ? T_DATA : T_SB;
        break;
    }
}

void k10_net_poll(void)
{
    if (announce) {
        announce = false;
        esp_netif_ip_info_t ip;
        esp_netif_get_ip_info(sta, &ip);
        deck_printf("wifi: connected, ip " IPSTR "\r\n", IP2STR(&ip.ip));
    }
    if (!telnet_on || !connected) {
        if (listen_fd >= 0) {
            telnet_close_all();
        }
        return;
    }
    if (listen_fd < 0) {
        telnet_listen();
        return;
    }
    if (client_fd < 0) {
        int fd = accept(listen_fd, NULL, NULL);
        if (fd >= 0) {
            fcntl(fd, F_SETFL, O_NONBLOCK);
            client_fd = fd;
            tstate = T_DATA;
            authed = false;
            tries = 0;
            pw_len = 0;
            /* We echo and we want characters as typed, not lines. */
            static const uint8_t hello[] = {255, 251, 1, 255, 251, 3};
            send(fd, hello, sizeof hello, 0);
            if (!k10_pw_exists()) {
                client_send("DeckOS: no password set. On the K10: passwd <password>\r\n");
                drop_client("refused a client: no password set");
                return;
            }
            client_send("DeckOS on UNIHIKER K10\r\npassword: ");
            deck_puts("\r\ntelnet: client connecting\r\n");
        }
        return;
    }
    uint8_t buf[64];
    int n = recv(client_fd, buf, sizeof buf, 0);
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
        drop_client("client left");
        return;
    }
    for (int i = 0; i < n; i++) {
        telnet_byte(buf[i]);
    }
}

bool k10_wifi_connected(void) { return connected; }

bool k10_wifi_ip(char *buf, size_t len)
{
    esp_netif_ip_info_t ip;
    if (!connected || sta == NULL || esp_netif_get_ip_info(sta, &ip) != ESP_OK) {
        return false;
    }
    snprintf(buf, len, IPSTR, IP2STR(&ip.ip));
    return true;
}

int k10_net_getc(void)
{
    if (rx_tail == rx_head) {
        return -1;
    }
    uint8_t c = rx[rx_tail];
    rx_tail = (rx_tail + 1) % RX_RING;
    return c;
}

void k10_net_write(const char *s, size_t len)
{
    if (client_fd >= 0 && authed) { /* nothing reaches a client before login */
        send(client_fd, s, len, MSG_DONTWAIT); /* drop rather than stall the deck */
    }
}

static void set_telnet(bool on)
{
    telnet_on = on;
    nvs_handle_t h;
    if (nvs_open("deck", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "telnet", on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

/* ------------------------------------------------------------ shell */

static void cmd_wifi(int argc, char **argv)
{
    if (argc == 1 || strcmp(argv[1], "status") == 0) {
        print_status();
    } else if (strcmp(argv[1], "scan") == 0) {
        scan();
    } else if (strcmp(argv[1], "join") == 0 && (argc == 3 || argc == 4)) {
        join(argv[2], argc == 4 ? argv[3] : NULL);
    } else if (strcmp(argv[1], "off") == 0) {
        want_connect = false;
        if (wifi_up) {
            wifi_config_t c = {0};
            esp_wifi_disconnect();
            esp_wifi_set_config(WIFI_IF_STA, &c); /* forget the saved network */
        }
        deck_puts("wifi: disconnected, network forgotten\r\n");
    } else {
        deck_puts("usage: wifi [scan | join <ssid> [pass] | off]\r\n");
    }
}

bool k10_telnet_active(void) { return client_fd >= 0 && authed; }
bool k10_wifi_running(void) { return wifi_up; }

void k10_telnet_off(void)
{
    set_telnet(false);
    if (client_fd >= 0) {
        drop_client("turned off");
    }
}

static void cmd_telnet(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "on") == 0) {
        if (!k10_pw_exists()) {
            deck_puts("set a password first: passwd <password>\r\n");
            return;
        }
        set_telnet(true);
    } else if (argc == 2 && strcmp(argv[1], "off") == 0) {
        k10_telnet_off();
    }
    deck_printf("telnet %s, %s\r\n", telnet_on ? "on, port 23" : "off",
                k10_pw_exists() ? "password required" : "no password set");
    if (telnet_on) {
        deck_puts(" not encrypted: trusted networks only\r\n");
    }
}

static const deck_cmd_t wifi_cmds[] = {
    {"wifi", "wifi [scan | join <ssid> [pass] | off]", cmd_wifi},
    {"telnet", "shell over the network: telnet [on|off]", cmd_telnet},
};

/* -------------------------------------------------------------- app */

static int init(void)
{
    wifi_start(); /* joins the saved network at boot, in the background */
    k10_net_tools_init();
    k10_gateway_init();
    return deck_shell_register(wifi_cmds, 2);
}

static void enter(void)
{
    deck_puts("\r\n-- wifi --\r\n A: scan  B: status\r\n");
    print_status();
}

static void event(const deck_event_t *ev)
{
    if (ev->type == DECK_EV_BUTTON && ev->source == 0) {
        scan();
    } else if (ev->type == DECK_EV_BUTTON && ev->source == 1) {
        print_status();
    }
}

const deck_app_t wifi_app = {
    .name = "wifi",
    .summary = "network + telnet",
    .init = init,
    .enter = enter,
    .event = event,
};

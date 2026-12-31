/* Deck link transports on the K10.
 *
 *   tcp   port 7777 over Wi-Fi: one peer at a time (e.g. the host simulator
 *         on your Mac: deckos_host --link <k10-ip>)
 *   uart  UART1 on the edge connector, 115200 8N1, 3.3 V logic. Default pins
 *         TX = P0 (GPIO1), RX = P1 (GPIO2); cross them over to the other
 *         board (TX->RX, RX->TX) and join the grounds.
 *
 * Both are off until turned on (saved in flash): "link tcp on", "link uart on".
 * A TCP peer takes over while connected; the UART comes back when it leaves.
 * Without a link key anyone who can connect can run commands: set one
 * ("link key") before turning TCP on. The key is kept in NVS, unencrypted. */
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"

#include "deck.h"
#include "deck_crypto.h"
#include "deck_link.h"
#include "deck_port.h"
#include "k10_board.h"

#define LINK_TCP_PORT 7777
#define LINK_UART UART_NUM_1
#define LINK_BAUD 115200

static bool tcp_on, uart_on, uart_ready;
static int tx_pin = 1, rx_pin = 2; /* P0, P1 */
static int listen_fd = -1, client_fd = -1;
static enum { ATT_NONE, ATT_TCP, ATT_UART } attached;

/* --------------------------------------------------------- settings */

static void load(void)
{
    nvs_handle_t h;
    if (nvs_open("deck", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t v;
    if (nvs_get_u8(h, "link_tcp", &v) == ESP_OK) {
        tcp_on = v != 0;
    }
    if (nvs_get_u8(h, "link_uart", &v) == ESP_OK) {
        uart_on = v != 0;
    }
    if (nvs_get_u8(h, "link_tx", &v) == ESP_OK) {
        tx_pin = v;
    }
    if (nvs_get_u8(h, "link_rx", &v) == ESP_OK) {
        rx_pin = v;
    }
    nvs_close(h);
}

static void save(void)
{
    nvs_handle_t h;
    if (nvs_open("deck", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u8(h, "link_tcp", tcp_on);
    nvs_set_u8(h, "link_uart", uart_on);
    nvs_set_u8(h, "link_tx", (uint8_t)tx_pin);
    nvs_set_u8(h, "link_rx", (uint8_t)rx_pin);
    nvs_commit(h);
    nvs_close(h);
}

/* -------------------------------------------------------- security */

bool deck_port_key_load(uint8_t key[32])
{
    nvs_handle_t h;
    size_t len = 32;
    if (nvs_open("deck", NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    bool ok = nvs_get_blob(h, "link_key", key, &len) == ESP_OK && len == 32;
    nvs_close(h);
    return ok;
}

bool deck_port_key_save(const uint8_t *key)
{
    nvs_handle_t h;
    if (nvs_open("deck", NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    esp_err_t e = key != NULL ? nvs_set_blob(h, "link_key", key, 32) : nvs_erase_key(h, "link_key");
    bool ok = (e == ESP_OK || (key == NULL && e == ESP_ERR_NVS_NOT_FOUND)) && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

/* The S3's generator is only truly random while the radio runs. A start-up
 * counter kept in NVS and a use counter make sure no output ever repeats
 * without it, which is all the link's nonces need. */
bool deck_port_random(uint8_t *buf, size_t len)
{
    static struct {
        uint32_t boots, uses;
        int64_t us;
        uint8_t hw[32];
    } in;
    if (in.uses == 0) {
        nvs_handle_t h;
        if (nvs_open("deck", NVS_READWRITE, &h) == ESP_OK) {
            nvs_get_u32(h, "boots", &in.boots);
            in.boots++;
            nvs_set_u32(h, "boots", in.boots);
            nvs_commit(h);
            nvs_close(h);
        }
    }
    bool strong = k10_wifi_running();
    while (len > 0) {
        uint8_t out[32];
        size_t n = len < sizeof out ? len : sizeof out;
        in.uses++;
        in.us = esp_timer_get_time();
        esp_fill_random(in.hw, sizeof in.hw);
        deck_sha256(&in, sizeof in, out);
        memcpy(buf, out, n);
        buf += n;
        len -= n;
        deck_wipe(out, sizeof out);
    }
    return strong;
}

/* A logged-in telnet client types into, and reads, the same console. */
bool deck_port_console_local(void) { return !k10_telnet_active(); }

/* -------------------------------------------------------- transports */

static void write_tcp(const uint8_t *d, size_t n, void *ctx)
{
    (void)ctx;
    while (client_fd >= 0 && n > 0) {
        int w = send(client_fd, d, n, 0);
        if (w < 0 && errno == EAGAIN) {
            vTaskDelay(1); /* socket buffer full: give lwIP a moment */
            continue;
        }
        if (w <= 0) {
            break;
        }
        d += w;
        n -= (size_t)w;
    }
}

static void write_uart(const uint8_t *d, size_t n, void *ctx)
{
    (void)ctx;
    uart_write_bytes(LINK_UART, d, n);
}

static bool uart_start(void)
{
    if (uart_ready) {
        return true;
    }
    uart_config_t cfg = {
        .baud_rate = LINK_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    if (uart_driver_install(LINK_UART, 1024, 1024, 0, NULL, 0) != ESP_OK) {
        return false;
    }
    uart_param_config(LINK_UART, &cfg);
    if (uart_set_pin(LINK_UART, tx_pin, rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK) {
        uart_driver_delete(LINK_UART);
        return false;
    }
    gpio_pullup_en(rx_pin); /* an unconnected RX idles high instead of picking up noise */
    uart_ready = true;
    return true;
}

static void uart_stop(void)
{
    if (uart_ready) {
        uart_driver_delete(LINK_UART);
        uart_ready = false;
    }
}

static void tcp_close_all(void)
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

static void tcp_listen(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        return;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(LINK_TCP_PORT), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0 || listen(fd, 1) != 0) {
        close(fd);
        return;
    }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    listen_fd = fd;
}

static void attach(int which)
{
    if (attached == which) {
        return;
    }
    attached = which;
    if (which == ATT_TCP) {
        deck_link_attach(write_tcp, NULL, "tcp");
    } else if (which == ATT_UART) {
        deck_link_attach(write_uart, NULL, "uart");
    } else {
        deck_link_detach();
    }
}

void k10_link_poll(void)
{
    /* TCP: listen while on and Wi-Fi is up */
    if (tcp_on && k10_wifi_connected()) {
        if (listen_fd < 0) {
            tcp_listen();
        } else if (client_fd < 0) {
            int fd = accept(listen_fd, NULL, NULL);
            if (fd >= 0) {
                fcntl(fd, F_SETFL, O_NONBLOCK);
                int one = 1;
                setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                client_fd = fd;
            }
        }
    } else if (listen_fd >= 0) {
        tcp_close_all();
    }
    if (client_fd >= 0) {
        attach(ATT_TCP);
        uint8_t buf[256];
        int n = recv(client_fd, buf, sizeof buf, 0);
        if (n > 0) {
            deck_link_rx(buf, (size_t)n);
        } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
            close(client_fd);
            client_fd = -1;
            attach(ATT_NONE);
        }
        return;
    }

    /* UART: the fallback */
    if (uart_on && uart_start()) {
        attach(ATT_UART);
        uint8_t buf[128];
        int n = uart_read_bytes(LINK_UART, buf, sizeof buf, 0);
        if (n > 0) {
            deck_link_rx(buf, (size_t)n);
        }
    } else {
        attach(ATT_NONE);
    }
}

/* Turn the TCP transport on or off (saved), and say how to reach it. */
void k10_link_set_tcp(bool on)
{
    tcp_on = on;
    save();
    if (!on) {
        tcp_close_all();
        if (attached == ATT_TCP) {
            attach(ATT_NONE);
        }
        deck_puts("link: tcp off\r\n");
        return;
    }
    char ip[16];
    if (k10_wifi_ip(ip, sizeof ip)) {
        deck_printf("link: tcp on, %s port %d\r\n Mac: deckos_host --link %s\r\n", ip, LINK_TCP_PORT, ip);
    } else {
        deck_puts("link: tcp on, waiting for Wi-Fi\r\n (wifi join <name> <pass>)\r\n");
    }
}

/* -------------------------------------------------- link subcommands */

static bool link_cmd(int argc, char **argv)
{
    if (argc == 1) {
        deck_printf(" tcp %s (port %d)%s\r\n", tcp_on ? "on" : "off", LINK_TCP_PORT,
                    client_fd >= 0 ? ", peer connected" : "");
        deck_printf(" uart %s, tx GPIO%d rx GPIO%d\r\n", uart_on ? "on" : "off", tx_pin, rx_pin);
        return true;
    }
    if (argc == 3 && strcmp(argv[1], "tcp") == 0) {
        k10_link_set_tcp(strcmp(argv[2], "on") == 0);
        if (tcp_on) {
            deck_puts(" no password: trusted networks only\r\n");
        }
        return true;
    }
    if (argc == 3 && strcmp(argv[1], "uart") == 0) {
        uart_on = strcmp(argv[2], "on") == 0;
        if (!uart_on) {
            if (attached == ATT_UART) {
                attach(ATT_NONE);
            }
            uart_stop();
        }
        save();
        deck_printf("link uart %s\r\n", uart_on ? "on" : "off");
        return true;
    }
    if (argc == 4 && strcmp(argv[1], "pins") == 0) {
        int tx = atoi(argv[2]), rx = atoi(argv[3]);
        if (tx < 0 || tx > 48 || rx < 0 || rx > 48 || tx == rx) {
            deck_puts("link pins <tx gpio> <rx gpio>\r\n");
            return true;
        }
        tx_pin = tx;
        rx_pin = rx;
        if (attached == ATT_UART) {
            attach(ATT_NONE);
        }
        uart_stop(); /* restarts on the new pins */
        save();
        deck_printf("link uart pins: tx GPIO%d rx GPIO%d\r\n", tx_pin, rx_pin);
        return true;
    }
    if (argc == 2 && strcmp(argv[1], "help") == 0) {
        deck_puts("link                status\r\n"
                  "link run <cmd>      run on the peer\r\n"
                  "link fwd keyword|all|off\r\n"
                  "link tcp on|off     port 7777\r\n"
                  "link uart on|off    edge P0/P1\r\n"
                  "link pins <tx> <rx> uart GPIOs\r\n");
        return true;
    }
    return false;
}

void k10_link_init(void)
{
    load();
    deck_link_set_port_cmd(link_cmd);
}

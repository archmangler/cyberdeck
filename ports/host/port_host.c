/* Host port: runs DeckOS in a terminal on macOS or Linux.
 * Console = stdin/stdout (raw mode when stdin is a terminal).
 * LEDs are kept in memory; 'led' shows them. Use 'btn' / 'btn long' for the
 * user button. When stdin is a pipe, DeckOS exits at end of input, which
 * makes scripted smoke tests easy: printf 'apps\nstats\n' | ./deckos_host
 *
 * Deck link transports (pick one):
 *   --link HOST[:PORT]       connect to a board over TCP (K10: link tcp on), port 7777
 *   --link-listen [PORT]     wait for a TCP peer, e.g. a second simulator
 *   --link-serial DEV[:BAUD] a serial port, e.g. a USB-serial adapter wired to
 *                            the K10's edge connector (default 115200)
 *   --link-key FILE          keep the link's key in FILE (created readable by
 *                            you only); without it "link key" lasts until exit */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE /* macOS: keep BSD socket and termios names visible */
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "deck.h"
#include "deck_link.h"
#include "deck_port.h"

#define LEDS 4u

static bool leds[LEDS];
static struct termios saved;
static bool raw_mode;
static bool input_done;

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static uint64_t start_us;

const char *deck_port_board_name(void) { return "host simulator"; }
uint32_t deck_port_cpu_hz(void) { return 0; }
uint32_t deck_port_millis(void) { return (uint32_t)((now_us() - start_us) / 1000u); }
uint32_t deck_port_micros(void) { return (uint32_t)(now_us() - start_us); }

void deck_port_write(const char *s, size_t len)
{
    fwrite(s, 1, len, stdout);
    fflush(stdout);
}

int deck_port_getc(void)
{
    unsigned char c;
    ssize_t n = read(STDIN_FILENO, &c, 1);
    if (n == 1) {
        return c;
    }
    if (n == 0 && !raw_mode) {
        input_done = true; /* end of piped input. In raw terminal mode (VMIN=0)
                              read() also returns 0 when no key is waiting. */
    }
    return -1;
}

unsigned deck_port_led_count(void) { return LEDS; }
void deck_port_led_set(unsigned i, bool on) { if (i < LEDS) leds[i] = on; }
bool deck_port_led_get(unsigned i) { return i < LEDS && leds[i]; }

/* ------------------------------------------------------ deck link */

static const char *key_file;

bool deck_port_random(uint8_t *buf, size_t len)
{
    FILE *f = fopen("/dev/urandom", "rb");
    bool ok = f != NULL && fread(buf, 1, len, f) == len;
    if (f != NULL) {
        fclose(f);
    }
    if (!ok) {
        fprintf(stderr, "no /dev/urandom\n");
        exit(1);
    }
    return true;
}

bool deck_port_key_load(uint8_t key[32])
{
    FILE *f = key_file != NULL ? fopen(key_file, "rb") : NULL;
    bool ok = f != NULL && fread(key, 1, 32, f) == 32;
    if (f != NULL) {
        fclose(f);
    }
    return ok;
}

bool deck_port_key_save(const uint8_t *key)
{
    if (key_file == NULL) {
        return false;
    }
    if (key == NULL) {
        return remove(key_file) == 0 || errno == ENOENT;
    }
    int fd = open(key_file, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    bool ok = fd >= 0 && fchmod(fd, 0600) == 0 && write(fd, key, 32) == 32;
    if (fd >= 0) {
        ok = close(fd) == 0 && ok;
    }
    return ok;
}

bool deck_port_console_local(void) { return true; }

static enum { LINK_NONE, LINK_TCP, LINK_LISTEN, LINK_SERIAL } link_mode;
static char link_host[128];
static char link_port[8] = "7777";
static int link_fd = -1, listen_fd = -1;
static uint32_t link_retry_ms;
static const char *link_name = "";

static void link_write(const uint8_t *d, size_t n, void *ctx)
{
    (void)ctx;
    while (link_fd >= 0 && n > 0) {
        ssize_t w = write(link_fd, d, n);
        if (w < 0 && (errno == EAGAIN || errno == EINTR)) {
            continue;
        }
        if (w <= 0) {
            break;
        }
        d += w;
        n -= (size_t)w;
    }
}

static void link_drop(void)
{
    if (link_fd >= 0) {
        close(link_fd);
        link_fd = -1;
        deck_link_detach();
    }
}

static void link_use(int fd)
{
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    if (link_mode != LINK_SERIAL) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    }
    link_fd = fd;
    deck_link_attach(link_write, NULL, link_name);
}

static int tcp_connect(void)
{
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(link_host, link_port, &hints, &res) != 0 || res == NULL) {
        return -1;
    }
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd >= 0 && connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static int tcp_listen(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)atoi(link_port));
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0 || listen(fd, 1) != 0) {
        close(fd);
        return -1;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    return fd;
}

static speed_t baud_const(long baud)
{
    switch (baud) {
    case 9600: return B9600;
    case 57600: return B57600;
    case 230400: return B230400;
    default: return B115200;
    }
}

static int serial_open(void)
{
    char dev[128];
    long baud = 115200;
    snprintf(dev, sizeof dev, "%s", link_host);
    char *colon = strrchr(dev, ':');
    if (colon != NULL) {
        *colon = '\0';
        baud = atol(colon + 1);
    }
    int fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        return -1;
    }
    struct termios t;
    tcgetattr(fd, &t);
    t.c_iflag = 0;
    t.c_oflag = 0;
    t.c_lflag = 0;
    t.c_cflag = CS8 | CREAD | CLOCAL;
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    cfsetispeed(&t, baud_const(baud));
    cfsetospeed(&t, baud_const(baud));
    tcsetattr(fd, TCSANOW, &t);
    return fd;
}

void deck_port_poll(void)
{
    uint32_t now = deck_port_millis();
    if (link_mode == LINK_NONE) {
        return;
    }
    if (link_fd < 0) {
        if (link_mode == LINK_LISTEN) {
            int fd = listen_fd >= 0 ? accept(listen_fd, NULL, NULL) : -1;
            if (fd >= 0) {
                link_use(fd);
            }
        } else if (now - link_retry_ms >= 3000u) {
            link_retry_ms = now;
            int fd = link_mode == LINK_TCP ? tcp_connect() : serial_open();
            if (fd >= 0) {
                link_use(fd);
            }
        }
        return;
    }
    uint8_t buf[256];
    ssize_t n = read(link_fd, buf, sizeof buf);
    if (n > 0) {
        deck_link_rx(buf, (size_t)n);
    } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        deck_puts("\r\nlink: connection closed\r\n");
        link_drop();
        link_retry_ms = now;
    }
}

static void parse_args(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        const char *next = i + 1 < argc ? argv[i + 1] : NULL;
        if (strcmp(argv[i], "--link") == 0 && next != NULL) {
            link_mode = LINK_TCP;
            link_name = "tcp";
            snprintf(link_host, sizeof link_host, "%s", next);
            char *colon = strrchr(link_host, ':');
            if (colon != NULL) {
                *colon = '\0';
                snprintf(link_port, sizeof link_port, "%s", colon + 1);
            }
            i++;
        } else if (strcmp(argv[i], "--link-listen") == 0) {
            link_mode = LINK_LISTEN;
            link_name = "tcp";
            if (next != NULL && next[0] != '-') {
                snprintf(link_port, sizeof link_port, "%s", next);
                i++;
            }
        } else if (strcmp(argv[i], "--link-serial") == 0 && next != NULL) {
            link_mode = LINK_SERIAL;
            link_name = "serial";
            snprintf(link_host, sizeof link_host, "%s", next);
            i++;
        } else if (strcmp(argv[i], "--link-key") == 0 && next != NULL) {
            key_file = next;
            i++;
        } else {
            fprintf(stderr, "usage: %s [--link-key FILE] [--link HOST[:PORT] | --link-listen [PORT] | --link-serial DEV[:BAUD]]\n",
                    argv[0]);
            exit(2);
        }
    }
    if (link_mode == LINK_LISTEN && (listen_fd = tcp_listen()) < 0) {
        fprintf(stderr, "can't listen on port %s\n", link_port);
        exit(1);
    }
    link_retry_ms = (uint32_t)-3000; /* try at once */
}

void deck_port_idle(void)
{
    struct timespec ts = {0, 1000000L}; /* 1 ms */
    nanosleep(&ts, NULL);
}

static void restore_terminal(void)
{
    if (raw_mode) {
        tcsetattr(STDIN_FILENO, TCSANOW, &saved);
    }
}

void deck_port_reboot(void)
{
    restore_terminal();
    exit(0);
}

int main(int argc, char **argv)
{
    start_us = now_us();
    parse_args(argc, argv);
    signal(SIGPIPE, SIG_IGN); /* a peer that hangs up must not kill the simulator */
    if (isatty(STDIN_FILENO)) {
        struct termios t;
        tcgetattr(STDIN_FILENO, &saved);
        t = saved;
        t.c_lflag &= (tcflag_t) ~(ICANON | ECHO | ISIG);
        t.c_cc[VMIN] = 0;
        t.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSANOW, &t);
        raw_mode = true;
        atexit(restore_terminal);
    } else {
        fcntl(STDIN_FILENO, F_SETFL, fcntl(STDIN_FILENO, F_GETFL) | O_NONBLOCK);
    }

    deck_init();
    {
        time_t now = time(NULL);
        struct tm g = *gmtime(&now);
        g.tm_isdst = -1;
        long tz_s = (long)difftime(now, mktime(&g)); /* local offset east of UTC */
        deck_time_set((uint32_t)now, (int16_t)(tz_s / 60), true);
    }
    while (!input_done) {
        deck_step();
    }
    deck_step(); /* drain events posted by the last command */
    deck_puts("\r\n");
    return 0;
}

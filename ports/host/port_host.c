/* Host port: runs DeckOS in a terminal on macOS or Linux.
 * Console = stdin/stdout (raw mode when stdin is a terminal).
 * LEDs are kept in memory; 'led' shows them. Use 'btn' / 'btn long' for the
 * user button. When stdin is a pipe, DeckOS exits at end of input, which
 * makes scripted smoke tests easy: printf 'apps\nstats\n' | ./deckos_host */
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "deck.h"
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
    if (n == 0) {
        input_done = true; /* EOF */
    }
    return -1;
}

unsigned deck_port_led_count(void) { return LEDS; }
void deck_port_led_set(unsigned i, bool on) { if (i < LEDS) leds[i] = on; }
bool deck_port_led_get(unsigned i) { return i < LEDS && leds[i]; }

void deck_port_poll(void) {}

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

int main(void)
{
    start_us = now_us();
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
    while (!input_done) {
        deck_step();
    }
    deck_step(); /* drain events posted by the last command */
    deck_puts("\r\n");
    return 0;
}

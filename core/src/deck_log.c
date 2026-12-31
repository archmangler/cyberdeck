/* The operations log: a ring of short, timestamped entries in RAM saying what
 * DeckOS did. Boards with a screen can show it; 'log' prints it anywhere.
 * Call it from the main loop only, not from interrupts or other tasks. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "deck.h"
#include "deck_port.h"

static deck_log_entry_t ring[DECK_LOG_LEN];
static uint32_t total; /* entries ever written; entry n lives in ring[n % LEN] */
static uint32_t first; /* oldest entry not cleared */

void deck_log(deck_log_sev_t sev, const char *tag, const char *fmt, ...)
{
    deck_log_entry_t *e = &ring[total % DECK_LOG_LEN];
    e->time_ms = deck_port_millis();
    e->sev = (uint8_t)sev;
    snprintf(e->tag, sizeof e->tag, "%s", tag);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->text, sizeof e->text, fmt, ap);
    va_end(ap);
    for (char *p = e->text; *p != '\0'; p++) {
        if (*p < 0x20 || *p > 0x7e) {
            *p = '?'; /* names from a peer must not smuggle in control codes */
        }
    }
    total++;
}

uint32_t deck_log_total(void) { return total; }

uint32_t deck_log_first(void)
{
    uint32_t kept = total > DECK_LOG_LEN ? total - DECK_LOG_LEN : 0;
    return first > kept ? first : kept;
}

const deck_log_entry_t *deck_log_get(uint32_t seq)
{
    return seq >= deck_log_first() && seq < total ? &ring[seq % DECK_LOG_LEN] : NULL;
}

void deck_log_clear(void) { first = total; }

/* Local time of day once the wall clock is known, time since boot until then. */
void deck_log_time(uint32_t at_ms, char out[9])
{
    uint32_t s = at_ms / 1000u, now;
    int16_t tz;
    if (deck_time_get(&now, &tz)) {
        uint32_t age = (deck_port_millis() - at_ms) / 1000u;
        s = (uint32_t)((int64_t)now - age + (int64_t)tz * 60) % 86400u;
    }
    snprintf(out, 9, "%02u:%02u:%02u", (unsigned)(s / 3600u % 100u), (unsigned)(s / 60u % 60u), (unsigned)(s % 60u));
}

/* Lays an entry out as lines of at most cols characters, continuation lines
 * indented under the tag. Returns the number of lines written. */
unsigned deck_log_wrap(const deck_log_entry_t *e, unsigned cols, char lines[][DECK_LOG_COLS + 1], unsigned max)
{
    if (cols > DECK_LOG_COLS) {
        cols = DECK_LOG_COLS;
    }
    char t[9];
    const char *p = e->text;
    unsigned n = 0;
    deck_log_time(e->time_ms, t);
    while (n < max && (n == 0 || *p != '\0')) {
        int head = n == 0 ? snprintf(lines[n], DECK_LOG_COLS + 1, "%s %-4s ", t, e->tag)
                          : snprintf(lines[n], DECK_LOG_COLS + 1, "%9s", "");
        size_t room = cols > (unsigned)head ? cols - (unsigned)head : 0;
        if (room == 0) {
            break;
        }
        size_t take = strlen(p);
        if (take > room) {
            take = room;
            while (take > 0 && p[take] != ' ') {
                take--;
            }
            if (take == 0) {
                take = room; /* one long word: cut it */
            }
        }
        memcpy(lines[n] + head, p, take);
        lines[n][(size_t)head + take] = '\0';
        p += take;
        while (*p == ' ') {
            p++;
        }
        n++;
    }
    return n;
}

static void cmd_log(int argc, char **argv)
{
    static const char mark[] = {' ', '!', '*'};
    uint32_t from = deck_log_first(), want = 20;
    if (argc > 1) {
        char *end;
        want = (uint32_t)strtoul(argv[1], &end, 10);
        if (strcmp(argv[1], "clear") == 0) {
            deck_log_clear();
            return;
        }
        if (strcmp(argv[1], "all") == 0) {
            want = DECK_LOG_LEN;
        } else if (*end != '\0' || want == 0) {
            deck_puts("usage: log [<n>|all|clear]\r\n");
            return;
        }
    }
    if (total - from > want) {
        from = total - want;
    }
    for (uint32_t i = from; i < total; i++) {
        const deck_log_entry_t *e = deck_log_get(i);
        char t[9];
        deck_log_time(e->time_ms, t);
        deck_printf("%c%s %-4s %s\r\n", mark[e->sev % 3u], t, e->tag, e->text);
    }
}

static const deck_cmd_t log_cmds[] = {
    {"log", "operations log: log [<n>|all|clear]", cmd_log},
};

void deck_log_init(void) { deck_shell_register(log_cmds, 1); }

/* Once per loop pass: turn silent queue overflows into a warning, at most one
 * a second. (The queue may be filled from an interrupt, so it can't log.) */
void deck_log_tick(uint32_t now_ms)
{
    static uint32_t seen, last_ms;
    uint32_t dropped = deck_stats.events_dropped;
    if (dropped != seen && now_ms - last_ms >= 1000u) {
        deck_log(DECK_LOG_WARN, "SYS", "%lu events dropped", (unsigned long)(dropped - seen));
        seen = dropped;
        last_ms = now_ms;
    }
}

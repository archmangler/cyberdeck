/* The deck clock: wall time for every board.
 *
 * A board that knows the real time (the K10 from the internet, the host
 * simulator from the Mac) sets it as authoritative. Boards that don't learn
 * it from their link peer. Time is kept as an offset from deck_port_millis(),
 * so it costs nothing to read. */
#include <stdio.h>
#include <time.h>

#include "deck.h"
#include "deck_port.h"

static bool known, authoritative, tz_known;
static uint32_t base_unix, base_ms;
static int16_t tz_min;

void deck_time_set(uint32_t unix_s, int16_t tz_offset_min, bool is_authoritative)
{
    if (authoritative && !is_authoritative) {
        if (!tz_known) { /* our own source wins over a peer's, but has no zone */
            tz_min = tz_offset_min;
            tz_known = true;
        }
        return;
    }
    base_unix = unix_s;
    base_ms = deck_port_millis();
    tz_min = tz_offset_min;
    known = tz_known = true;
    authoritative = is_authoritative;
}

void deck_time_set_utc(uint32_t unix_s)
{
    bool had = tz_known;
    deck_time_set(unix_s, had ? tz_min : 0, true);
    tz_known = had;
}

bool deck_time_get(uint32_t *unix_s, int16_t *tz_offset_min)
{
    if (!known) {
        return false;
    }
    if (unix_s != NULL) {
        *unix_s = base_unix + (deck_port_millis() - base_ms) / 1000u;
    }
    if (tz_offset_min != NULL) {
        *tz_offset_min = tz_min;
    }
    return true;
}

bool deck_time_authoritative(void) { return known && authoritative; }

bool deck_time_format(char *buf, size_t len)
{
    uint32_t now;
    int16_t tz;
    if (!deck_time_get(&now, &tz)) {
        snprintf(buf, len, "time unknown");
        return false;
    }
    time_t local = (time_t)now + (time_t)tz * 60;
    struct tm *t = gmtime(&local);
    if (t == NULL) {
        snprintf(buf, len, "time unknown");
        return false;
    }
    int a = tz < 0 ? -tz : tz;
    snprintf(buf, len, "%04d-%02d-%02d %02d:%02d:%02d UTC%c%d%s", t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
             t->tm_hour, t->tm_min, t->tm_sec, tz < 0 ? '-' : '+', a / 60, a % 60 == 30 ? ":30" : (a % 60 == 45 ? ":45" : ""));
    return true;
}

static void cmd_date(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    char buf[40];
    if (deck_time_format(buf, sizeof buf)) {
        deck_printf("%s (%s)\r\n", buf, authoritative ? "own clock" : "from the linked board");
    } else {
        deck_puts("time unknown: no internet time and no linked board that knows it\r\n");
    }
}

static const deck_cmd_t time_cmds[] = {
    {"date", "wall-clock time", cmd_date},
};

void deck_time_init(void) { deck_shell_register(time_cmds, 1); }

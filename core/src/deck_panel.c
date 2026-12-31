/* Deck status panel: see deck_panel.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "deck_panel.h"

#define RECENT_MS 60000u /* a damaged frame is news for this long */

bool deck_telem_get(const char *telem, const char *key, char *out, size_t len)
{
    size_t kl = strlen(key);
    if (len == 0) {
        return false;
    }
    out[0] = '\0';
    for (const char *p = telem; *p != '\0';) {
        size_t word = strcspn(p, " ");
        if (word > kl && strncmp(p, key, kl) == 0 && p[kl] == '=') {
            size_t n = word - kl - 1;
            n = n < len - 1 ? n : len - 1;
            memcpy(out, p + kl + 1, n);
            out[n] = '\0';
            return true;
        }
        p += word;
        p += strspn(p, " ");
    }
    return false;
}

static void duration(uint32_t s, char *out, size_t len)
{
    unsigned long h = s / 3600u, m = s / 60u % 60u;
    if (h >= 100) {
        snprintf(out, len, "%lud%02luh", h / 24u, h % 24u);
    } else if (h > 0) {
        snprintf(out, len, "%lu:%02lu:%02lu", h, m, (unsigned long)(s % 60u));
    } else {
        snprintf(out, len, "%lu:%02lu", m, (unsigned long)(s % 60u));
    }
}

/* left, then right aligned to the last column; right wins if both don't fit */
static void line(deck_panel_line_t *l, const char *left, const char *right, bool warn)
{
    int r = (int)strlen(right);
    r = r > DECK_PANEL_COLS ? DECK_PANEL_COLS : r;
    int room = DECK_PANEL_COLS - r;
    snprintf(l->text, sizeof l->text, "%-*.*s%.*s", room, room > 0 && r > 0 ? room - 1 : room, left, r, right);
    l->warn = warn;
}

void deck_panel_build(const deck_link_status_t *st, uint32_t now, deck_panel_line_t out[DECK_PANEL_ROWS])
{
    char a[40], b[40], v[16], w[16];
    bool known = st->peer_board[0] != '\0';
    bool have = st->peer_telem[0] != '\0';
    uint32_t age = now - st->telem_ms;
    bool stale = known && (!st->up || (have && age >= DECK_PANEL_STALE_MS));
    const char *telem = have && !stale ? st->peer_telem : ""; /* never show old readings as live */

    if (!known) {
        line(&out[0], "No board linked", "", true);
    } else if (!st->up) {
        duration((now - st->last_rx_ms) / 1000u, v, sizeof v);
        snprintf(b, sizeof b, "LOST %s", v);
        line(&out[0], st->peer_board, b, true);
    } else {
        duration((now - st->up_since_ms) / 1000u, v, sizeof v);
        snprintf(b, sizeof b, "linked %s", v);
        line(&out[0], st->peer_board, b, false);
    }

    bool t = deck_telem_get(telem, "temp", v, 8), h = deck_telem_get(telem, "rh", w, 8);
    snprintf(a, sizeof a, "Temp  %s%s", t ? v : "--", t ? " C" : "");
    snprintf(b, sizeof b, "Humidity %3s%s", h ? w : "--", h ? "%" : " ");
    line(&out[1], a, b, stale);

    bool x = deck_telem_get(telem, "lux", v, 8), p = deck_telem_get(telem, "pose", w, 10);
    snprintf(a, sizeof a, "Light %s%s", x ? v : "--", x ? " lux" : "");
    line(&out[2], a, deck_telem_get(telem, "moving", v, 4) && v[0] == '1' ? "moving" : p ? w : "", stale);

    bool recent = st->rx_errors > 0 && now - st->last_error_ms < RECENT_MS;
    if (st->up) {
        snprintf(a, sizeof a, "Link  %lu ms %s", (unsigned long)st->rtt_ms, st->secured ? "secured" : "open");
    } else {
        snprintf(a, sizeof a, "Link  --");
    }
    if (st->rejected > 0) {
        recent = recent || now - st->last_reject_ms < RECENT_MS;
        snprintf(b, sizeof b, "refused %lu", (unsigned long)st->rejected);
    } else {
        snprintf(b, sizeof b, "err %lu", (unsigned long)st->rx_errors);
    }
    line(&out[3], a, b, stale || recent);

    if (have) {
        snprintf(a, sizeof a, "Data  %lu s old", (unsigned long)(age / 1000u));
    } else {
        snprintf(a, sizeof a, "Data  --");
    }
    b[0] = '\0';
    if (deck_telem_get(telem, "up", v, 11)) {
        duration((uint32_t)strtoul(v, NULL, 10) + age / 1000u, w, sizeof w);
        snprintf(b, sizeof b, "uptime %s", w);
    }
    line(&out[4], a, b, stale);
}

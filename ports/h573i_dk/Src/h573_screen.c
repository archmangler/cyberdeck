/* The H573I-DK's 240x240 LCD (ST7789 on the FMC bus, via the ST BSP) as a
 * 30 x 15 text screen: 8x8 font drawn 8x16, like the K10.
 *
 * Three views: the linked board's sensors and link health above the operations
 * log, the log alone under a two-row status bar, and a mirror of the console.
 * Until told otherwise it shows the first once a board has linked. Text goes into a character grid; each main-loop
 * pass draws at most one changed row, so drawing never holds up the console. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "deck.h"
#include "deck_link.h"
#include "deck_panel.h"
#include "deck_port.h"
#include "font8x8_basic.h"
#include "h573_mic.h"
#include "h573_screen.h"
#include "stm32h573i_discovery_lcd.h"

#define W 240
#define H 240
#define COLS (W / 8)
#define ROWS (H / 16)
#define BAR 2 /* status rows above the log */
#define PANEL (DECK_PANEL_ROWS + 2) /* bar, panel and log heading above the log */

/* RGB565 */
#define BLACK 0x0000u
#define GREEN 0x07E0u
#define DIM 0x0480u
#define AMBER 0xFD20u
#define RED 0xF9A6u

typedef enum { ST_NORMAL, ST_DIM, ST_WARN, ST_ERROR, ST_BAR, ST_BAR_WARN, ST_HEAD } style_t;
static const uint16_t colours[][2] = { /* foreground, background */
    [ST_NORMAL] = {GREEN, BLACK}, [ST_DIM] = {DIM, BLACK},      [ST_WARN] = {AMBER, BLACK},
    [ST_ERROR] = {RED, BLACK},    [ST_BAR] = {BLACK, GREEN},    [ST_BAR_WARN] = {BLACK, AMBER},
    [ST_HEAD] = {BLACK, DIM},
};

typedef struct {
    char ch[ROWS][COLS];
    uint8_t style[ROWS][COLS];
} page_t;

static page_t shown;   /* what the panel shows, or will once dirty rows are drawn */
static page_t console; /* the console mirror, kept up to date in both views */
static bool dirty[ROWS];
static int cur_x, cur_y; /* console cursor */
static bool ready, console_changed;
static enum { VIEW_AUTO, VIEW_STATUS, VIEW_LOG, VIEW_CONSOLE } view;
static uint32_t orientation = LCD_ORIENTATION_LANDSCAPE; /* 2: upright on the desk */
static uint16_t rowbuf[W * 16];
static uint32_t log_seen, bar_ms;
static bool refresh_all = true;

/* ------------------------------------------------------------ drawing */

static uint16_t pixel(int x, int y)
{
    int r = y / 16, c = x / 8;
    unsigned char bits = (unsigned char)font8x8_basic[(unsigned char)shown.ch[r][c] & 0x7f][y % 16 / 2];
    return colours[shown.style[r][c]][(bits >> (x % 8)) & 1u ? 0 : 1]; /* bit 0 = leftmost */
}

static bool draw_row(int r)
{
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < W; x++) {
            rowbuf[y * W + x] = pixel(x, r * 16 + y);
        }
    }
    return BSP_LCD_FillRGBRect(0, 0, (uint32_t)r * 16u, (uint8_t *)rowbuf, W, 16) == BSP_ERROR_NONE;
}

static bool draw_dirty(int max_rows)
{
    bool ok = true;
    for (int r = 0; r < ROWS && max_rows > 0; r++) {
        if (dirty[r]) {
            dirty[r] = false;
            ok = draw_row(r) && ok;
            max_rows--;
        }
    }
    return ok;
}

static void put_row(int r, const char *ch, const uint8_t *style)
{
    if (memcmp(shown.ch[r], ch, COLS) != 0 || memcmp(shown.style[r], style, COLS) != 0) {
        memcpy(shown.ch[r], ch, COLS);
        memcpy(shown.style[r], style, COLS);
        dirty[r] = true;
    }
}

/* One line of text in one style, except the first dim_cols characters. */
static void put_text(int r, const char *text, style_t style, int dim_cols)
{
    char ch[COLS];
    uint8_t st[COLS];
    size_t n = strlen(text);
    for (int c = 0; c < COLS; c++) {
        ch[c] = (size_t)c < n ? text[c] : ' ';
        st[c] = (uint8_t)(c < dim_cols ? ST_DIM : style);
    }
    put_row(r, ch, st);
}

/* -------------------------------------------------------- log view */

static bool with_panel(void)
{
    return view == VIEW_STATUS || (view == VIEW_AUTO && deck_link_status()->peer_board[0] != '\0');
}

static void show_bar(void)
{
    char left[COLS + 1], right[COLS + 1], line[2 * COLS + 2], t[9];
    uint32_t now = deck_port_millis();
    bool clock = deck_time_get(NULL, NULL);

    deck_log_time(now, t);
    snprintf(right, sizeof right, "%s%s", clock ? "" : "up ", t);
    snprintf(line, sizeof line, "%-*s%s", COLS - (int)strlen(right), h573_mic_live() ? "MIC LIVE" : "DeckOS " DECK_VERSION, right);
    put_text(0, line, h573_mic_live() ? ST_BAR_WARN : ST_BAR, 0);

    unsigned long drops = deck_stats.events_dropped;
    if (with_panel()) {
        deck_panel_line_t p[DECK_PANEL_ROWS];
        deck_panel_build(deck_link_status(), now, p);
        put_text(1, p[0].text, p[0].warn ? ST_BAR_WARN : ST_HEAD, 0);
        for (int i = 1; i < DECK_PANEL_ROWS; i++) {
            put_text(1 + i, p[i].text, p[i].warn ? ST_WARN : ST_NORMAL, 6);
        }
        snprintf(right, sizeof right, "%lu loops/s drop %lu", (unsigned long)deck_stats.loops_per_sec, drops);
        snprintf(line, sizeof line, "%-*s%s", COLS - (int)strlen(right), "Log", right);
        put_text(PANEL - 1, line, drops > 0 ? ST_BAR_WARN : ST_HEAD, 0);
        return;
    }
    snprintf(left, sizeof left, "%lu loops/s drop %lu", (unsigned long)deck_stats.loops_per_sec, drops);
    snprintf(right, sizeof right, "link %s", deck_link_status()->up ? "up" : "--");
    snprintf(line, sizeof line, "%-*s%s", COLS - (int)strlen(right), left, right);
    put_text(1, line, drops > 0 ? ST_BAR_WARN : ST_BAR, 0);
}

static void show_log(int top)
{
    static const style_t by_sev[] = {ST_NORMAL, ST_WARN, ST_ERROR};
    char lines[ROWS - BAR][DECK_LOG_COLS + 1];
    uint32_t first = deck_log_first(), end = deck_log_total(), from = end;
    int used = 0;

    /* newest entries that fit, then drawn oldest first */
    while (from > first) {
        int n = (int)deck_log_wrap(deck_log_get(from - 1u), COLS, lines, ROWS - BAR);
        if (used + n > ROWS - top) {
            break;
        }
        used += n;
        from--;
    }
    int r = top;
    for (; from < end; from++) {
        const deck_log_entry_t *e = deck_log_get(from);
        int n = (int)deck_log_wrap(e, COLS, lines, (unsigned)(ROWS - r));
        for (int i = 0; i < n; i++) {
            put_text(r++, lines[i], by_sev[e->sev % 3u], 8);
        }
    }
    while (r < ROWS) {
        put_text(r++, "", ST_NORMAL, 0);
    }
}

/* ---------------------------------------------------- console view */

static void newline(void)
{
    cur_x = 0;
    if (++cur_y >= ROWS) {
        memmove(console.ch[0], console.ch[1], (ROWS - 1) * COLS);
        memset(console.ch[ROWS - 1], ' ', COLS);
        cur_y = ROWS - 1;
    }
}

void h573_screen_write(const char *s, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c == '\n') {
            newline();
        } else if (c == '\r') {
            cur_x = 0;
        } else if (c == '\b') {
            cur_x -= cur_x > 0;
        } else if (c >= 0x20 && c < 0x7f) {
            if (cur_x >= COLS) {
                newline();
            }
            console.ch[cur_y][cur_x++] = c;
        }
    }
    console_changed = true;
}

/* -------------------------------------------------------- main loop */

static void update(void)
{
    static bool had_mic;
    uint32_t now = deck_port_millis();
    bool mic = h573_mic_live();
    if (mic != had_mic) {
        had_mic = mic;
        refresh_all = true;
    }
    if (view == VIEW_CONSOLE) {
        if (refresh_all || console_changed) {
            if (mic) { /* covers the oldest console line */
                put_text(0, "MIC LIVE", ST_BAR_WARN, 0);
            }
            for (int r = mic ? 1 : 0; r < ROWS; r++) {
                put_row(r, console.ch[r], console.style[r]);
            }
        }
        console_changed = false;
    } else {
        /* the clock can change what times the entries show */
        static bool had_clock, had_panel;
        static uint32_t first_seen;
        bool clock = deck_time_get(NULL, NULL);
        bool panel = with_panel();
        if (panel != had_panel) {
            had_panel = panel;
            refresh_all = true;
        }
        if (refresh_all || clock != had_clock || log_seen != deck_log_total() || first_seen != deck_log_first()) {
            had_clock = clock;
            log_seen = deck_log_total();
            first_seen = deck_log_first();
            show_log(panel ? PANEL : BAR);
        }
        if (refresh_all || now - bar_ms >= 1000u) {
            bar_ms = now;
            show_bar();
        }
    }
    refresh_all = false;
}

void h573_screen_poll(void)
{
    if (ready) {
        update();
        draw_dirty(1);
    }
}

/* ---------------------------------------------------------- command */

/* Draws everything, then reads pixels back from the panel's own memory and
 * compares them: tells a working display from one that only looks set up. */
static void check(void)
{
    update();
    memset(dirty, true, sizeof dirty);
    uint32_t t0 = deck_port_micros();
    bool ok = draw_dirty(ROWS);
    uint32_t us = deck_port_micros() - t0;
    unsigned n = 0, bad = 0, lit = 0;

    /* The ST7789 needs about 450 ns per read of picture memory; the BSP's bus
     * timing (70 ns) suits writes and registers only and returns stale pixels. */
    uint32_t timing = FMC_Bank1_R->BTCR[1];
    FMC_Bank1_R->BTCR[1] = (timing & ~(FMC_BTRx_ADDSET_Msk | FMC_BTRx_DATAST_Msk)) |
                           (15u << FMC_BTRx_ADDSET_Pos) | (110u << FMC_BTRx_DATAST_Pos);
    for (int y = 0; y < H; y += 3) {
        for (int x = 0; x < W; x += 3) {
            uint32_t got = 0;
            uint16_t want = pixel(x, y);
            ok = BSP_LCD_ReadPixel(0, (uint32_t)x, (uint32_t)y, &got) == BSP_ERROR_NONE && ok;
            if (((got ^ want) & 0xFFFFu) != 0 && bad++ < 3) {
                deck_printf(" %d,%d: want %04x got %04lx\r\n", x, y, want, (unsigned long)got);
            }
            lit += want != BLACK;
            n++;
        }
    }
    FMC_Bank1_R->BTCR[1] = timing;
    deck_printf("screen: %u of %u pixels match, %u lit, full redraw %lu us, bus %s\r\n", n - bad, n, lit,
                (unsigned long)us, ok ? "ok" : "ERROR");
}

static void dump(void)
{
    page_t copy = shown; /* printing changes the mirror */
    for (int r = 0; r < ROWS; r++) {
        deck_printf("|%.*s|\r\n", COLS, copy.ch[r]);
    }
}

static void cmd_screen(int argc, char **argv)
{
    const char *a = argc > 1 ? argv[1] : "";
    if (!ready) {
        deck_puts("screen: not working (init failed)\r\n");
    } else if (strcmp(a, "auto") == 0 || strcmp(a, "status") == 0 || strcmp(a, "log") == 0 ||
               strcmp(a, "console") == 0) {
        view = a[0] == 'a' ? VIEW_AUTO : a[0] == 's' ? VIEW_STATUS : a[0] == 'l' ? VIEW_LOG : VIEW_CONSOLE;
        refresh_all = true;
    } else if (strcmp(a, "rotate") == 0) {
        orientation = (orientation + 1u) % 4u;
        BSP_LCD_SetOrientation(0, orientation);
        memset(dirty, true, sizeof dirty);
        deck_printf("screen: orientation %lu\r\n", (unsigned long)orientation);
    } else if (strcmp(a, "check") == 0) {
        check();
    } else if (strcmp(a, "dump") == 0) {
        dump();
    } else {
        deck_printf("screen: showing the %s, orientation %lu\r\nusage: screen auto|status|log|console|rotate|check|dump\r\n",
                    view == VIEW_CONSOLE ? "console" : with_panel() ? "deck status and log" : "log", (unsigned long)orientation);
    }
}

static const deck_cmd_t cmds[] = {
    {"screen", "LCD: screen auto|status|log|console|rotate..", cmd_screen},
};

void h573_screen_init(void)
{
    memset(&shown, ' ', sizeof shown.ch);
    memset(&console, ' ', sizeof console.ch);
    deck_shell_register(cmds, 1);
    ready = BSP_LCD_Init(0, orientation) == BSP_ERROR_NONE;
    if (!ready) {
        deck_log(DECK_LOG_ERROR, "SYS", "screen failed to start");
        return;
    }
    memset(dirty, true, sizeof dirty);
    draw_dirty(ROWS); /* the panel powers up with noise: clear it first */
}

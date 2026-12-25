/* listen: a live sound meter on the K10's microphone (k10_audio.c). Loud
 * sounds (a clap, a shout) become DECK_EV_KEYWORD events (source 2), the same event type the voice
 * recogniser sends.
 *   A: reset counters   B: change trigger level   hold A: home
 * Shell: mic [threshold <dBFS>] */
#include <stdlib.h>
#include <string.h>

#include "deck.h"
#include "deck_port.h"
#include "k10_board.h"

#define GREEN K10_RGB565(0, 255, 0)
#define AMBER K10_RGB565(255, 160, 0)
#define DIM K10_RGB565(0, 120, 0)
#define BLACK 0
#define METER_X 8
#define METER_Y 120
#define METER_W 224
#define METER_H 40
#define FLOOR_DB (-70)

static int level_db10 = FLOOR_DB * 10; /* dBFS x10 */
static int peak_db10 = FLOOR_DB * 10;
static int threshold_db = -20;
static uint32_t triggers, last_trigger_ms, last_draw_ms, peak_ms;
static bool mic_ok;

static int db_to_x(int db10)
{
    int x = (db10 - FLOOR_DB * 10) * METER_W / (-FLOOR_DB * 10);
    return x < 0 ? 0 : (x > METER_W ? METER_W : x);
}

static void draw_static(void)
{
    k10_lcd_fill(0, 0, K10_LCD_W, K10_LCD_H, BLACK);
    k10_lcd_text(8, 16, "-- listen --", GREEN, BLACK);
    k10_lcd_text(8, 40, "sound meter and", DIM, BLACK);
    k10_lcd_text(8, 56, "clap trigger", DIM, BLACK);
    k10_lcd_text(8, 276, "A reset  B trigger lvl", DIM, BLACK);
    k10_lcd_text(8, 296, "hold A: home", DIM, BLACK);
}

static void draw_dynamic(void)
{
    int lv = level_db10, pk = peak_db10;
    int x = db_to_x(lv), xp = db_to_x(pk), xt = db_to_x(threshold_db * 10);
    k10_lcd_fill(METER_X, METER_Y, x, METER_H, lv >= threshold_db * 10 ? AMBER : GREEN);
    k10_lcd_fill(METER_X + x, METER_Y, METER_W - x, METER_H, K10_RGB565(0, 30, 0));
    k10_lcd_fill(METER_X + xp, METER_Y, 2, METER_H, GREEN);       /* peak marker */
    k10_lcd_fill(METER_X + xt, METER_Y - 8, 2, METER_H + 16, AMBER); /* trigger level */
    char line[64];
    snprintf(line, sizeof line, "level %4d dB  peak %4d", lv / 10, pk / 10);
    k10_lcd_text(8, 176, line, GREEN, BLACK);
    snprintf(line, sizeof line, "trigger %4d dB  hits %lu", threshold_db, (unsigned long)triggers);
    k10_lcd_text(8, 200, line, AMBER, BLACK);
}

static void enter(void)
{
    k10_screen_claim(true);
    draw_static();
    mic_ok = k10_audio_start();
    if (!mic_ok) {
        k10_lcd_text(8, 120, "mic init failed", AMBER, BLACK);
    }
}

static void tick(uint32_t now)
{
    if (!mic_ok) {
        return;
    }
    level_db10 = k10_audio_level_db10();
    if (level_db10 > peak_db10 || now - peak_ms > 1000) { /* hold the peak ~1 s */
        peak_db10 = level_db10;
        peak_ms = now;
    }
    if (level_db10 >= threshold_db * 10 && now - last_trigger_ms > 400) {
        last_trigger_ms = now;
        triggers++;
        deck_event_post(DECK_EV_KEYWORD, 2 /* source: mic */, 1 /* "loud sound" */);
    }
    if (now - last_trigger_ms > 150) {
        for (unsigned i = 0; i < 3; i++) {
            deck_port_led_set(i, false); /* end of the trigger flash */
        }
    }
    if (now - last_draw_ms >= 80) {
        last_draw_ms = now;
        draw_dynamic();
    }
}

static void event(const deck_event_t *ev)
{
    if (ev->type == DECK_EV_KEYWORD) {
        /* flash the RGB LEDs on a trigger: in step 2 this is "keyword heard" */
        for (unsigned i = 0; i < 3; i++) {
            deck_port_led_set(i, true);
        }
        deck_printf("listen: trigger %lu\r\n", (unsigned long)triggers);
    } else if (ev->type == DECK_EV_BUTTON && ev->source == 0) {
        triggers = 0;
        peak_db10 = FLOOR_DB * 10;
    } else if (ev->type == DECK_EV_BUTTON && ev->source == 1) {
        threshold_db = threshold_db <= -50 ? -10 : threshold_db - 10; /* -10, -20 ... -50 */
    }
}

static void exit_app(void)
{
    for (unsigned i = 0; i < 3; i++) {
        deck_port_led_set(i, false);
    }
    k10_screen_claim(false);
}

static void cmd_mic(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "threshold") == 0) {
        threshold_db = atoi(argv[2]);
    }
    if (!mic_ok) {
        mic_ok = k10_audio_start();
    }
    level_db10 = k10_audio_level_db10();
    deck_printf("mic level %d dBFS, peak %d, trigger %d, hits %lu\r\n", level_db10 / 10, peak_db10 / 10,
                threshold_db, (unsigned long)triggers);
}

static const deck_cmd_t mic_cmds[] = {
    {"mic", "microphone level: mic [threshold <dB>]", cmd_mic},
};

static int init(void) { return deck_shell_register(mic_cmds, 1); }

const deck_app_t listen_app = {
    .name = "listen",
    .summary = "mic meter + clap",
    .init = init,
    .enter = enter,
    .tick = tick,
    .event = event,
    .exit = exit_app,
};

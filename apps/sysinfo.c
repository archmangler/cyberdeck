/* sysinfo: the "under the hood" panel. Prints board, clock and live
 * telemetry every few seconds while in front; a button press refreshes now. */
#include "deck.h"
#include "deck_port.h"

#define REFRESH_MS 5000u

static uint32_t last_ms;

static void show(void)
{
    uint32_t up = deck_port_millis() / 1000u;
    deck_printf("\r\n%s @ %lu MHz\r\n", deck_port_board_name(),
                (unsigned long)(deck_port_cpu_hz() / 1000000u));
    char t[40];
    if (deck_time_format(t, sizeof t)) {
        deck_printf(" %s\r\n", t);
    }
    deck_printf(" up %lus  %lu loops/s\r\n", (unsigned long)up,
                (unsigned long)deck_stats.loops_per_sec);
    deck_printf(" max tick %lu us\r\n", (unsigned long)deck_stats.max_tick_us);
    deck_printf(" events %lu, dropped %lu\r\n", (unsigned long)deck_stats.events_posted,
                (unsigned long)deck_stats.events_dropped);
}

static void enter(void)
{
    deck_puts("\r\n-- sysinfo --\r\n press: refresh  hold: home\r\n");
    show();
    last_ms = deck_port_millis();
}

static void tick(uint32_t now_ms)
{
    if (now_ms - last_ms >= REFRESH_MS) {
        last_ms = now_ms;
        show();
        deck_shell_prompt();
    }
}

static void event(const deck_event_t *ev)
{
    if (ev->type == DECK_EV_BUTTON) {
        show();
        deck_shell_prompt();
    }
}

const deck_app_t sysinfo_app = {
    .name = "sysinfo",
    .summary = "board + telemetry",
    .enter = enter,
    .tick = tick,
    .event = event,
};

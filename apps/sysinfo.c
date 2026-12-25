/* sysinfo: the "under the hood" panel. Prints board, clock and live
 * telemetry every few seconds while in front; a button press refreshes now. */
#include "deck.h"
#include "deck_port.h"

#define REFRESH_MS 5000u

static uint32_t last_ms;

static void show(void)
{
    uint32_t up = deck_port_millis() / 1000u;
    deck_printf("\r\n[sysinfo] %s @ %lu MHz | up %lus | %lu loops/s | max tick %lu us | ev %lu/%lu drop\r\n",
                deck_port_board_name(), (unsigned long)(deck_port_cpu_hz() / 1000000u),
                (unsigned long)up, (unsigned long)deck_stats.loops_per_sec,
                (unsigned long)deck_stats.max_tick_us, (unsigned long)deck_stats.events_posted,
                (unsigned long)deck_stats.events_dropped);
}

static void enter(void)
{
    deck_puts("\r\n-- sysinfo -- (button: refresh, long press: home)\r\n");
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
    .summary = "board, clock and live telemetry",
    .enter = enter,
    .tick = tick,
    .event = event,
};

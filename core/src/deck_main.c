#include "deck.h"
#include "deck_link.h"
#include "deck_port.h"

static void banner(void)
{
    deck_puts("\r\n");
    deck_puts(" ___         _   ___  ___\r\n");
    deck_puts("|   \\ ___ __| |_/ _ \\/ __|\r\n");
    deck_puts("| |) / -_) _| / / (_) \\__ \\\r\n");
    deck_puts("|___/\\___\\__|_\\_\\\\___/|___/\r\n\r\n");
    deck_printf(" DeckOS %s\r\n %s @ %lu MHz\r\n", DECK_VERSION, deck_port_board_name(),
                (unsigned long)(deck_port_cpu_hz() / 1000000u));
    deck_puts(" type help for commands\r\n hold the main button: home\r\n\r\n");
}

void deck_init(void)
{
    deck_event_reset();
    banner();
    deck_log(DECK_LOG_INFO, "SYS", "boot, DeckOS " DECK_VERSION);
    deck_log_init();
    deck_link_init();
    deck_intent_init();
    deck_time_init();
    deck_apps_init();
    deck_shell_init();
    deck_app_home();
    deck_shell_prompt();
}

void deck_step(void)
{
    uint32_t now = deck_port_millis();
    bool busy = false;

    int c;
    while ((c = deck_port_getc()) >= 0) {
        deck_shell_feed(c);
        busy = true;
    }

    deck_port_poll();

    deck_event_t ev;
    while (deck_event_pop(&ev)) {
        busy = true;
        deck_link_on_event(&ev);
        if (ev.type == DECK_EV_BUTTON || ev.type == DECK_EV_BUTTON_LONG) {
            deck_log(DECK_LOG_INFO, "BTN", "%s%u %s", (ev.source & DECK_SRC_REMOTE) ? "peer " : "",
                     (unsigned)(ev.source & ~DECK_SRC_REMOTE), ev.type == DECK_EV_BUTTON ? "press" : "hold");
        }
        const deck_app_t *app = deck_app_current();
        /* Long press of button 0 is "home", except in the launcher itself,
         * which uses it to open the selected app. */
        if (ev.type == DECK_EV_BUTTON_LONG && ev.source == 0 && app != deck_apps[0]) {
            deck_app_home();
            deck_shell_prompt();
            continue;
        }
        if (app != NULL && app->event != NULL) {
            app->event(&ev);
        }
    }

    const deck_app_t *app = deck_app_current();
    if (app != NULL && app->tick != NULL) {
        uint32_t t0 = deck_port_micros();
        app->tick(now);
        uint32_t dt = deck_port_micros() - t0;
        if (dt > deck_stats.max_tick_us) {
            deck_stats.max_tick_us = dt;
        }
    }

    deck_telemetry_tick(now);
    deck_link_tick(deck_port_millis()); /* not now: frames may have arrived since */
    deck_log_tick(now);

    if (!busy) {
        deck_port_idle();
    }
}

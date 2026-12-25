/* Launcher: the home app. Until the screen UI exists it draws on the console.
 * One-button control, so it works on any board:
 *   short press  -> move the cursor to the next app
 *   long press   -> open the app under the cursor
 * (Everywhere else a long press means "home"; the core forwards it here only
 * when the launcher is already in front.) The 'run <app>' command also works. */
#include "deck.h"

static size_t cursor; /* index into deck_apps; 0 is the launcher itself */

static void show(void)
{
    deck_puts("\r\n-- launcher --\r\n");
    for (size_t i = 1; i < deck_app_count(); i++) {
        const deck_app_t *a = deck_app_at(i);
        deck_printf(" %c %-10s %s\r\n", i == cursor ? '>' : ' ', a->name, a->summary);
    }
    deck_puts(" button: next   long press: open   or type: run <app>\r\n");
}

static void enter(void)
{
    if (cursor == 0 || cursor >= deck_app_count()) {
        cursor = 1;
    }
    show();
}

static void event(const deck_event_t *ev)
{
    size_t n = deck_app_count();
    if (n < 2) {
        return;
    }
    if (ev->type == DECK_EV_BUTTON) {
        cursor = cursor + 1 < n ? cursor + 1 : 1;
        show();
        deck_shell_prompt();
    } else if (ev->type == DECK_EV_BUTTON_LONG) {
        deck_app_switch(deck_app_at(cursor)->name);
        deck_shell_prompt();
    }
}

const deck_app_t launcher_app = {
    .name = "launcher",
    .summary = "pick an app",
    .enter = enter,
    .event = event,
};

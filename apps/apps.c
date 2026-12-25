/* The app table. The first entry is the launcher, which "home" returns to.
 * To add an app: write apps/<name>.c with a deck_app_t, declare it here,
 * add it to the table and to APP_SRCS in the Makefile. */
#include "deck.h"

extern const deck_app_t launcher_app;
extern const deck_app_t sysinfo_app;
extern const deck_app_t ledlab_app;

const deck_app_t *const deck_apps[] = {
    &launcher_app,
    &sysinfo_app,
    &ledlab_app,
    NULL,
};

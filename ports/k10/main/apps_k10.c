/* The K10's app table: the shared diagnostics (sysinfo, ledlab) plus the
 * apps that need K10 hardware. Replaces apps/apps.c in this build. */
#include "deck.h"

extern const deck_app_t launcher_app;
extern const deck_app_t camera_app;
extern const deck_app_t listen_app;
extern const deck_app_t wifi_app;
extern const deck_app_t voice_app;
extern const deck_app_t env_app;
extern const deck_app_t sentry_app;
extern const deck_app_t vision_app;
extern const deck_app_t sysinfo_app;
extern const deck_app_t ledlab_app;

const deck_app_t *const deck_apps[] = {
    &launcher_app,
    &camera_app,
    &listen_app,
    &wifi_app,
    &voice_app,
    &env_app,
    &sentry_app,
    &vision_app,
    &sysinfo_app, /* diagnostics: board and loop health */
    &ledlab_app,  /* diagnostics: LED and button check */
    NULL,
};

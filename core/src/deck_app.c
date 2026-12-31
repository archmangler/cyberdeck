#include <string.h>

#include "deck.h"

static const deck_app_t *current;

size_t deck_app_count(void)
{
    size_t n = 0;
    while (deck_apps[n] != NULL) {
        n++;
    }
    return n;
}

const deck_app_t *deck_app_at(size_t index)
{
    return index < deck_app_count() ? deck_apps[index] : NULL;
}

const deck_app_t *deck_app_find(const char *name)
{
    for (size_t i = 0; deck_apps[i] != NULL; i++) {
        if (strcmp(deck_apps[i]->name, name) == 0) {
            return deck_apps[i];
        }
    }
    return NULL;
}

const deck_app_t *deck_app_current(void)
{
    return current;
}

static void switch_to(const deck_app_t *app)
{
    if (app == current) {
        return;
    }
    if (current != NULL && current->exit != NULL) {
        current->exit();
    }
    current = app;
    if (app != NULL) {
        deck_log(DECK_LOG_INFO, "APP", "open %s", app->name);
    }
    deck_stats.app_switches++;
    if (current != NULL && current->enter != NULL) {
        current->enter();
    }
}

int deck_app_switch(const char *name)
{
    const deck_app_t *app = deck_app_find(name);
    if (app == NULL) {
        return -1;
    }
    switch_to(app);
    return 0;
}

void deck_app_home(void)
{
    switch_to(deck_apps[0]);
}

void deck_apps_init(void)
{
    current = NULL;
    for (size_t i = 0; deck_apps[i] != NULL; i++) {
        if (deck_apps[i]->init != NULL && deck_apps[i]->init() != 0) {
            deck_printf("deck: app '%s' failed to init\r\n", deck_apps[i]->name);
            deck_log(DECK_LOG_ERROR, "APP", "%s failed to start", deck_apps[i]->name);
        }
    }
}

/* Intents: small, board-independent actions such as "open sysinfo".
 * The K10 turns speech into intents and runs them locally or sends them to
 * the peer over the deck link, which runs them here. */
#include <stdio.h>
#include <string.h>

#include "deck.h"
#include "deck_port.h"
#include "deck_power.h"

static void reply(char *msg, size_t len, const char *text)
{
    if (msg != NULL && len > 0) {
        snprintf(msg, len, "%s", text);
    }
}

static bool (*extra)(const char *intent, char *msg, size_t msg_len);
void deck_intent_set_extra(bool (*fn)(const char *, char *, size_t)) { extra = fn; }

static bool run_intent(const char *intent, char *msg, size_t msg_len)
{
    if (strcmp(intent, "home") == 0) {
        deck_app_home();
        reply(msg, msg_len, "home");
        return true;
    }
    if (strncmp(intent, "open ", 5) == 0) {
        const char *name = intent + 5;
        if (deck_app_find(name) == NULL) {
            if (msg != NULL && msg_len > 0) {
                snprintf(msg, msg_len, "no app '%s' on %s", name, deck_port_board_name());
            }
            return false;
        }
        if (deck_app_current() != deck_app_find(name)) {
            deck_app_switch(name);
        }
        if (msg != NULL && msg_len > 0) {
            snprintf(msg, msg_len, "opened %s", name);
        }
        return true;
    }
    if (strcmp(intent, "lights on") == 0 || strcmp(intent, "lights off") == 0) {
        bool on = intent[8] == 'n';
        for (unsigned i = 0; i < deck_port_led_count(); i++) {
            deck_port_led_set(i, on);
        }
        reply(msg, msg_len, on ? "lights on" : "lights off");
        return true;
    }
    if (strcmp(intent, "power down") == 0) {
        return deck_power_peer_asks(msg, msg_len);
    }
    if (extra != NULL && extra(intent, msg, msg_len)) {
        return true;
    }
    if (msg != NULL && msg_len > 0) {
        snprintf(msg, msg_len, "unknown intent '%s'", intent);
    }
    return false;
}

bool deck_intent_run(const char *intent, char *msg, size_t msg_len)
{
    bool ok = run_intent(intent, msg, msg_len);
    deck_log(ok ? DECK_LOG_INFO : DECK_LOG_WARN, "DO", "%s%s", ok ? "" : "failed: ", intent);
    return ok;
}

static void cmd_do(int argc, char **argv)
{
    char intent[64] = "", msg[64];
    size_t o = 0;
    for (int i = 1; i < argc && o < sizeof intent - 1; i++) {
        o += (size_t)snprintf(intent + o, sizeof intent - o, i > 1 ? " %s" : "%s", argv[i]);
    }
    if (argc < 2) {
        deck_puts("usage: do home | do open <app> | do lights on|off\r\n");
        return;
    }
    bool ok = deck_intent_run(intent, msg, sizeof msg);
    deck_printf("%s: %s\r\n", ok ? "ok" : "failed", msg);
}

static const deck_cmd_t intent_cmds[] = {
    {"do", "run an intent: do home | open <app> | lights on|off", cmd_do},
};

void deck_intent_init(void) { deck_shell_register(intent_cmds, 1); }

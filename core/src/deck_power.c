#include "deck_power.h"

#include <stdio.h>
#include <string.h>

#include "deck.h"
#include "deck_link.h"
#include "deck_port.h"

#define ANSWER "powering down"

static const deck_power_t *pw;
static enum { AWAKE, ASKED, GOING } state;
static uint32_t since_ms;

bool deck_power_pending(void) { return state != AWAKE; }

static void tell(bool ok, const char *msg)
{
    deck_printf("power: %s\r\n", msg);
    if (!ok) {
        deck_log(DECK_LOG_WARN, "SYS", "power down: %s", msg);
    }
    if (pw->done != NULL) {
        pw->done(ok, msg);
    }
}

static void go(const char *who)
{
    state = GOING;
    since_ms = deck_port_millis();
    deck_log(DECK_LOG_WARN, "SYS", "power down, asked by %s", who);
    tell(true, pw->wake_hint);
}

bool deck_power_down(bool all)
{
    if (pw == NULL || state != AWAKE) {
        return false;
    }
    if (!all) {
        go("this board");
        return true;
    }
    if (!deck_link_status()->up || !deck_link_status()->secured) {
        tell(false, "no secured link to the other board, staying on");
        return false;
    }
    if (!deck_link_send_intent("power down")) {
        tell(false, "could not ask the other board, staying on");
        return false;
    }
    state = ASKED;
    since_ms = deck_port_millis();
    deck_puts("power: asking the other board first\r\n");
    return true;
}

bool deck_power_ack(bool ok, const char *msg)
{
    /* An older answer, to something else, must not send us to sleep. */
    if (state != ASKED || (ok && strcmp(msg, ANSWER) != 0)) {
        return false;
    }
    if (ok) {
        go("this board, both");
    } else {
        state = AWAKE;
        tell(false, "the other board refused, staying on");
    }
    return true;
}

bool deck_power_peer_asks(char *msg, size_t len)
{
    const char *no = pw == NULL || !pw->obey_peer      ? "does not power down for others"
                     : !deck_link_status()->secured    ? "power down needs a secured link"
                                                       : NULL;
    if (msg != NULL && len > 0) {
        snprintf(msg, len, "%s", no != NULL ? no : ANSWER);
    }
    if (no == NULL && state != GOING) {
        go("the linked board");
    }
    return no == NULL;
}

void deck_power_tick(void)
{
    uint32_t age = deck_port_millis() - since_ms;
    if (state == ASKED && age >= DECK_POWER_ACK_MS) {
        state = AWAKE;
        tell(false, "no answer from the other board, staying on");
    } else if (state == GOING && age >= DECK_POWER_WAIT_MS) {
        state = AWAKE;
        pw->sleep();
    }
}

static void cmd_power(int argc, char **argv)
{
    bool down = argc >= 2 && strcmp(argv[1], "down") == 0;
    bool all = argc == 3 && strcmp(argv[2], "all") == 0;
    if (!down || (argc == 3 && !all) || argc > 3) {
        deck_puts("usage: power down [all]\r\n");
    } else if (deck_link_in_remote_cmd() && (all || !pw->obey_peer || !deck_link_status()->secured)) {
        deck_puts("power: not from the other board\r\n");
    } else {
        deck_power_down(all);
    }
}

static const deck_cmd_t cmds[] = {
    {"power", "sleep until a button is held: power down [all]", cmd_power},
};

void deck_power_init(const deck_power_t *p)
{
    pw = p;
    state = AWAKE;
    deck_shell_register(cmds, 1);
}

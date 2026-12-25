/* Host unit tests for the DeckOS core. Uses its own fake port and app table. */
#include <stdio.h>
#include <string.h>

#include "deck.h"
#include "deck_port.h"

static int failures, checks;
#define CHECK(cond)                                                                \
    do {                                                                           \
        checks++;                                                                  \
        if (!(cond)) {                                                             \
            failures++;                                                            \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
        }                                                                          \
    } while (0)

/* ---------------------------------------------------------- fake port */
static uint32_t fake_ms;
static char out[4096];
static size_t out_len;
static bool leds[4];

const char *deck_port_board_name(void) { return "test"; }
uint32_t deck_port_cpu_hz(void) { return 1000000u; }
uint32_t deck_port_millis(void) { return fake_ms; }
uint32_t deck_port_micros(void) { return fake_ms * 1000u; }
void deck_port_write(const char *s, size_t len)
{
    if (out_len + len < sizeof out) {
        memcpy(out + out_len, s, len);
        out_len += len;
        out[out_len] = '\0';
    }
}
int deck_port_getc(void) { return -1; }
unsigned deck_port_led_count(void) { return 4; }
void deck_port_led_set(unsigned i, bool on) { if (i < 4) leds[i] = on; }
bool deck_port_led_get(unsigned i) { return i < 4 && leds[i]; }
void deck_port_poll(void) {}
void deck_port_idle(void) {}
void deck_port_reboot(void) {}

static void clear_out(void) { out_len = 0; out[0] = '\0'; }

/* ----------------------------------------------------------- fake apps */
static char trace[256];
static void log_call(const char *s) { strncat(trace, s, sizeof trace - strlen(trace) - 1); }

static int events_seen_a, events_seen_b;
static void a_enter(void) { log_call("A+"); }
static void a_exit(void) { log_call("A-"); }
static void a_event(const deck_event_t *e) { (void)e; events_seen_a++; }
static void b_enter(void) { log_call("B+"); }
static void b_exit(void) { log_call("B-"); }
static void b_event(const deck_event_t *e) { (void)e; events_seen_b++; }

static const deck_app_t app_a = {"home", "test launcher", NULL, a_enter, NULL, a_event, a_exit};
static const deck_app_t app_b = {"other", "test app", NULL, b_enter, NULL, b_event, b_exit};
const deck_app_t *const deck_apps[] = {&app_a, &app_b, NULL};

/* --------------------------------------------------------------- tests */
static void test_event_queue(void)
{
    deck_event_reset();
    deck_event_t e;
    CHECK(!deck_event_pop(&e));
    fake_ms = 42;
    CHECK(deck_event_post(DECK_EV_BUTTON, 1, 7));
    CHECK(deck_event_post(DECK_EV_KEY, 0, 'x'));
    CHECK(deck_event_pop(&e) && e.type == DECK_EV_BUTTON && e.source == 1 && e.arg == 7 && e.time_ms == 42);
    CHECK(deck_event_pop(&e) && e.type == DECK_EV_KEY && e.arg == 'x');
    CHECK(!deck_event_pop(&e));

    uint32_t dropped = deck_stats.events_dropped;
    for (unsigned i = 0; i < DECK_EVENT_QUEUE_LEN; i++) {
        CHECK(deck_event_post(DECK_EV_USER, 0, i));
    }
    CHECK(!deck_event_post(DECK_EV_USER, 0, 999)); /* full */
    CHECK(deck_stats.events_dropped == dropped + 1);
    for (unsigned i = 0; i < DECK_EVENT_QUEUE_LEN; i++) {
        CHECK(deck_event_pop(&e) && e.arg == i); /* FIFO order kept across wrap */
    }
    CHECK(!deck_event_pop(&e));
}

static void test_app_switching(void)
{
    trace[0] = '\0';
    deck_apps_init();
    CHECK(deck_app_count() == 2);
    CHECK(deck_app_find("other") == &app_b);
    CHECK(deck_app_find("nope") == NULL);
    deck_app_home();
    CHECK(deck_app_current() == &app_a);
    CHECK(deck_app_switch("other") == 0);
    CHECK(deck_app_switch("other") == 0); /* already in front: no re-enter */
    CHECK(deck_app_switch("nope") == -1);
    deck_app_home();
    CHECK(strcmp(trace, "A+A-B+B-A+") == 0);
}

static void test_long_press_goes_home(void)
{
    deck_event_reset();
    deck_app_switch("other");
    events_seen_b = 0;
    deck_event_post(DECK_EV_BUTTON, 0, 0);
    deck_step();
    CHECK(events_seen_b == 1);               /* short press reaches the app */
    deck_event_post(DECK_EV_BUTTON_LONG, 0, 0);
    deck_step();
    CHECK(deck_app_current() == &app_a);     /* long press: home */
    CHECK(events_seen_b == 1);               /* ...and is not forwarded */
    events_seen_a = 0;
    deck_event_post(DECK_EV_BUTTON_LONG, 0, 0);
    deck_step();
    CHECK(deck_app_current() == &app_a);
    CHECK(events_seen_a == 1);               /* in the launcher it is forwarded */
}

static void test_shell(void)
{
    char buf[64] = "  led   2  on ";
    char *argv[DECK_SHELL_MAX_ARGS];
    int argc = deck_shell_split(buf, argv, DECK_SHELL_MAX_ARGS);
    CHECK(argc == 3 && strcmp(argv[0], "led") == 0 && strcmp(argv[1], "2") == 0 && strcmp(argv[2], "on") == 0);

    char q[] = "wifi join \"My Home Net\" secret";
    argc = deck_shell_split(q, argv, DECK_SHELL_MAX_ARGS);
    CHECK(argc == 4 && strcmp(argv[2], "My Home Net") == 0 && strcmp(argv[3], "secret") == 0);

    char cmd1[] = "led 2 on";
    deck_shell_exec(cmd1);
    CHECK(leds[2]);
    char cmd2[] = "led 2 toggle";
    deck_shell_exec(cmd2);
    CHECK(!leds[2]);

    clear_out();
    char cmd3[] = "led 9 on";
    deck_shell_exec(cmd3);
    CHECK(strstr(out, "0..3") != NULL);

    clear_out();
    char cmd4[] = "frobnicate";
    deck_shell_exec(cmd4);
    CHECK(strstr(out, "unknown command") != NULL);

    char cmd5[] = "run other";
    deck_shell_exec(cmd5);
    CHECK(deck_app_current() == &app_b);
    char cmd6[] = "home";
    deck_shell_exec(cmd6);
    CHECK(deck_app_current() == &app_a);

    /* typed input, with a backspace and CR LF */
    deck_shell_init();
    const char *keys = "led 1 o\x7fon\r\n";
    for (const char *k = keys; *k; k++) {
        deck_shell_feed(*k);
    }
    CHECK(leds[1]);
}

static int extra_runs, extra_argc;
static void cmd_extra(int argc, char **argv) { (void)argv; extra_runs++; extra_argc = argc; }
static const deck_cmd_t extra_cmds[] = {{"zap", "test command", cmd_extra}};

static void test_shell_register(void)
{
    CHECK(deck_shell_register(extra_cmds, 1) == 0);
    char cmd[] = "zap a b";
    deck_shell_exec(cmd);
    CHECK(extra_runs == 1 && extra_argc == 3);
    clear_out();
    char help[] = "help";
    deck_shell_exec(help);
    CHECK(strstr(out, "zap") != NULL);
}

static void test_telemetry(void)
{
    uint32_t loops0 = deck_stats.loops;
    fake_ms = 10000;
    deck_telemetry_tick(fake_ms);
    for (int i = 0; i < 49; i++) {
        deck_telemetry_tick(fake_ms + 500);
    }
    deck_telemetry_tick(fake_ms + 1000);
    CHECK(deck_stats.loops == loops0 + 51);
    CHECK(deck_stats.loops_per_sec == 50);
}

int main(void)
{
    test_event_queue();
    test_app_switching();
    test_long_press_goes_home();
    test_shell();
    test_shell_register();
    test_telemetry();
    printf("%d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}

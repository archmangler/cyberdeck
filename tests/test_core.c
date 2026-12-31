/* Host unit tests for the DeckOS core. Uses its own fake port and app table. */
#include <stdio.h>
#include <string.h>

#include "deck.h"
#include "deck_link.h"
#include "deck_port.h"
#include "deck_panel.h"
#include "deck_ring.h"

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

/* ------------------------------------------------------------ link */
/* The wire loops back to the same board: we talk to ourselves. */
static uint8_t wire[4096];
static size_t wire_len;
static void wire_write(const uint8_t *d, size_t n, void *ctx)
{
    (void)ctx;
    if (wire_len + n <= sizeof wire) {
        memcpy(wire + wire_len, d, n);
        wire_len += n;
    }
}
static void wire_deliver(void)
{
    static uint8_t copy[sizeof wire];
    size_t n = wire_len;
    memcpy(copy, wire, n);
    wire_len = 0; /* replies written while handling land in the fresh buffer */
    deck_link_rx(copy, n);
}
static int count_of(const char *hay, const char *needle)
{
    int c = 0;
    for (const char *p = strstr(hay, needle); p != NULL; p = strstr(p + 1, needle)) {
        c++;
    }
    return c;
}

static size_t telem_extra_fn(char *buf, size_t len) { return (size_t)snprintf(buf, len, "temp=21.5"); }

static int intent_ok;
static char intent_msg[80];
static void on_intent_ack(bool ok, const char *msg)
{
    intent_ok = ok;
    snprintf(intent_msg, sizeof intent_msg, "%s", msg);
}

static void test_intents(void)
{
    char msg[64];
    deck_app_home();
    CHECK(deck_intent_run("open other", msg, sizeof msg) && deck_app_current() == &app_b);
    CHECK(deck_intent_run("home", msg, sizeof msg) && deck_app_current() == &app_a);
    CHECK(!deck_intent_run("open nope", msg, sizeof msg) && strstr(msg, "nope") != NULL);
    CHECK(deck_intent_run("lights on", msg, sizeof msg) && leds[0] && leds[3]);
    CHECK(deck_intent_run("lights off", NULL, 0) && !leds[0] && !leds[3]);
    CHECK(!deck_intent_run("dance", msg, sizeof msg));
}

static void test_time(void)
{
    char buf[40];
    fake_ms = 1000;
    CHECK(!deck_time_get(NULL, NULL));
    CHECK(!deck_time_format(buf, sizeof buf));
    deck_time_set(1798250000u, 420, false); /* 2026-12-26 01:53:20 UTC, from a peer */
    CHECK(!deck_time_authoritative());
    fake_ms = 6000;
    uint32_t t;
    CHECK(deck_time_get(&t, NULL) && t == 1798250005u);
    CHECK(deck_time_format(buf, sizeof buf) && strcmp(buf, "2026-12-26 08:53:25 UTC+7") == 0);
    deck_time_set(1798250100u, -330, true);
    deck_time_set(1u, 0, false); /* a peer can't override our own clock */
    CHECK(deck_time_get(&t, NULL) && t == 1798250100u);
    CHECK(deck_time_format(buf, sizeof buf) && strstr(buf, "UTC-5:30") != NULL);
}

static void test_link_framing(void)
{
    CHECK(deck_link_crc16((const uint8_t *)"123456789", 9) == 0x29B1);

    uint8_t in[300], enc[320], dec[300];
    for (int i = 0; i < 300; i++) {
        in[i] = (uint8_t)(i % 7 == 0 ? 0 : i); /* zeros and a run longer than 254 bytes */
    }
    size_t e = deck_link_cobs_encode(in, 300, enc, sizeof enc);
    CHECK(e > 300 && memchr(enc, 0, e) == NULL);
    CHECK(deck_link_cobs_decode(enc, e, dec, sizeof dec) == 300 && memcmp(in, dec, 300) == 0);
    uint8_t run[260];
    memset(run, 0x55, sizeof run);
    e = deck_link_cobs_encode(run, sizeof run, enc, sizeof enc);
    CHECK(deck_link_cobs_decode(enc, e, dec, sizeof dec) == sizeof run && memcmp(run, dec, sizeof run) == 0);
    CHECK(deck_link_cobs_encode(in, 300, enc, 100) == 0); /* too small */
}

static void test_link_session(void)
{
    deck_event_t ev;
    while (deck_event_pop(&ev)) {
    }
    fake_ms = 50000;
    wire_len = 0;
    deck_link_attach(wire_write, NULL, "loop");
    CHECK(deck_link_status()->attached && !deck_link_status()->up);
    deck_link_tick(fake_ms); /* sends hello */
    CHECK(wire_len > 0 && wire[wire_len - 1] == 0);
    clear_out();
    wire_deliver();
    CHECK(deck_link_status()->up);
    CHECK(strcmp(deck_link_status()->peer_board, "test") == 0);
    CHECK(strcmp(deck_link_status()->peer_version, DECK_VERSION) == 0);
    CHECK(strstr(out, "link: up") != NULL);
    deck_link_tick(fake_ms); /* hello reply, first ping and telemetry */
    wire_deliver();
    wire_deliver(); /* pong */
    wire_deliver();
    CHECK(wire_len == 0);

    /* a corrupted frame is counted and dropped */
    uint32_t errs = deck_link_status()->rx_errors, frames = deck_link_status()->rx_frames;
    deck_link_send_event(DECK_EV_USER, 3, 4);
    wire[1] ^= 0x40;
    wire_deliver();
    CHECK(deck_link_status()->rx_errors == errs + 1 && deck_link_status()->rx_frames == frames);
    CHECK(!deck_event_pop(&ev));

    /* keyword events are forwarded and arrive marked remote; buttons are not */
    deck_event_t kw = {DECK_EV_KEYWORD, DECK_SRC_VOICE, 5, 0};
    deck_event_t btn = {DECK_EV_BUTTON, 0, 0, 0};
    deck_link_on_event(&btn);
    CHECK(wire_len == 0);
    deck_link_on_event(&kw);
    wire_deliver();
    CHECK(deck_event_pop(&ev) && ev.type == DECK_EV_KEYWORD && ev.source == (DECK_SRC_VOICE | DECK_SRC_REMOTE) &&
          ev.arg == 5);
    deck_event_t again = ev; /* a remote event is never sent back */
    deck_link_on_event(&again);
    CHECK(wire_len == 0);

    /* remote command: runs on the peer, output comes back */
    leds[3] = false;
    clear_out();
    CHECK(deck_link_run("led 3 on"));
    wire_deliver(); /* peer runs it */
    CHECK(leds[3]);
    wire_deliver(); /* OUT/DONE back */
    clear_out();
    CHECK(deck_link_run("version"));
    wire_deliver();
    wire_deliver();
    CHECK(count_of(out, DECK_VERSION) >= 2); /* printed by the peer and relayed to us */

    /* intents: run on the peer, answer comes back */
    intent_ok = -1;
    deck_link_set_intent_ack_handler(on_intent_ack);
    CHECK(deck_link_send_intent("open other"));
    wire_deliver(); /* peer runs it */
    CHECK(deck_app_current() == &app_b);
    wire_deliver(); /* ack */
    CHECK(intent_ok == 1 && strstr(intent_msg, "other") != NULL);
    CHECK(deck_link_send_intent("open nothing"));
    wire_deliver();
    wire_deliver();
    CHECK(intent_ok == 0 && strstr(intent_msg, "no app") != NULL);
    deck_app_home();

    /* time: an authoritative board shares its clock; ours (unknown) adopts it */
    deck_time_set(1798250000u, 420, true);
    CHECK(deck_time_authoritative());
    for (uint32_t step = 0; step < DECK_LINK_TIME_MS; step += DECK_LINK_PING_MS) {
        fake_ms += DECK_LINK_PING_MS; /* pings keep the link up meanwhile */
        deck_link_tick(fake_ms);
        wire_deliver(); /* includes our own TIME: ignored, we are authoritative */
        wire_deliver();
    }
    CHECK(deck_link_status()->up);
    uint32_t t1;
    int16_t tz1;
    CHECK(deck_time_get(&t1, &tz1) && tz1 == 420 && t1 >= 1798250000u);
    char tb[40];
    CHECK(deck_time_format(tb, sizeof tb) && strstr(tb, "UTC+7") != NULL);
    wire_deliver();

    /* telemetry and ping; a port can add its own values */
    deck_link_set_telem_extra(telem_extra_fn);
    fake_ms += DECK_LINK_TELEM_MS;
    deck_link_tick(fake_ms);
    wire_deliver();
    wire_deliver();
    CHECK(strstr(deck_link_status()->peer_telem, "app=") != NULL);
    CHECK(strstr(deck_link_status()->peer_telem, " temp=21.5") != NULL);
    deck_link_set_telem_extra(NULL);

    /* silence: the link drops */
    fake_ms += DECK_LINK_TIMEOUT_MS + 1;
    deck_link_tick(fake_ms);
    CHECK(!deck_link_status()->up);
    deck_link_detach();
    CHECK(!deck_link_status()->attached);
}

static void cmd_secret(int argc, char **argv) { (void)argc; (void)argv; }
static const deck_cmd_t secret_cmds[] = {{"joinnet", "takes a password", cmd_secret}};

static const deck_log_entry_t *last_log(void) { return deck_log_get(deck_log_total() - 1); }

static void test_log(void)
{
    char l[8][DECK_LOG_COLS + 1];

    /* severity, tag and text are kept; control characters are not */
    deck_log(DECK_LOG_WARN, "LINK", "lost %s", "a\x1b[2Jb");
    CHECK(last_log()->sev == DECK_LOG_WARN && strcmp(last_log()->tag, "LINK") == 0);
    CHECK(strcmp(last_log()->text, "lost a?[2Jb") == 0);

    /* clear, then overfill: only the newest entries stay */
    deck_log_clear();
    CHECK(deck_log_first() == deck_log_total() && deck_log_get(deck_log_first()) == NULL);
    uint32_t start = deck_log_total();
    for (unsigned i = 0; i < DECK_LOG_LEN + 5u; i++) {
        deck_log(DECK_LOG_INFO, "SYS", "n%u", i);
    }
    CHECK(deck_log_first() == start + 5u && deck_log_get(start + 4u) == NULL);
    CHECK(strcmp(deck_log_get(start + 5u)->text, "n5") == 0);

    /* wrapping: whole words, indented, never wider than asked */
    deck_log(DECK_LOG_INFO, "APP", "one two three four five six seven");
    unsigned n = deck_log_wrap(last_log(), 30, l, 8);
    CHECK(n == 2 && strstr(l[0], " APP  one two three") != NULL);
    CHECK(strcmp(l[1], "         four five six seven") == 0);
    deck_log(DECK_LOG_INFO, "APP", "%s", "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrs");
    n = deck_log_wrap(last_log(), 30, l, 8);
    CHECK(n == 3);
    for (unsigned i = 0; i < n; i++) {
        CHECK(strlen(l[i]) <= 30);
    }
    CHECK(deck_log_wrap(last_log(), 30, l, 1) == 1);
    deck_log(DECK_LOG_INFO, "SYS", "%s", "");
    CHECK(deck_log_wrap(last_log(), 30, l, 8) == 1);

    /* added commands are logged without their arguments */
    CHECK(deck_shell_register(secret_cmds, 1) == 0);
    char j[] = "joinnet home hunter2";
    deck_shell_exec(j);
    CHECK(strcmp(last_log()->text, "joinnet ...") == 0);
    char u[] = "hunter2";
    deck_shell_exec(u);
    CHECK(last_log()->sev == DECK_LOG_WARN && strstr(last_log()->text, "hunter2") == NULL);
    char led[] = "led 1 on";
    deck_shell_exec(led);
    CHECK(strcmp(last_log()->text, "led1 on") == 0);
    CHECK(strcmp(deck_log_get(deck_log_total() - 2)->text, "led 1 on") == 0);

    /* the log command */
    deck_log_init();
    clear_out();
    char c[] = "log 2";
    deck_shell_exec(c);
    CHECK(strstr(out, "led1 on") != NULL && strstr(out, "CMD  log ...") != NULL);
    CHECK(strstr(out, "CMD  led 1 on") == NULL); /* only the last two */
    clear_out();
    char bad[] = "log 5x";
    deck_shell_exec(bad);
    CHECK(strstr(out, "usage: log") != NULL);

    /* dropped events become one warning */
    fake_ms += 5000;
    deck_stats.events_dropped += 3;
    deck_log_tick(fake_ms);
    CHECK(last_log()->sev == DECK_LOG_WARN && strstr(last_log()->text, "events dropped") != NULL);
    uint32_t t = deck_log_total();
    deck_log_tick(fake_ms + 2000);
    CHECK(deck_log_total() == t);

    /* the clock is known by now (UTC+7): entries show local time of day */
    char hms[9];
    deck_time_set(1798250000u, 420, true); /* 01:53:20 UTC */
    deck_log_time(deck_port_millis(), hms);
    CHECK(strcmp(hms, "08:53:20") == 0);
}

static void test_ring(void)
{
    static volatile uint8_t mem[8];
    deck_ring_t r = {mem, sizeof mem, 0xFFFFFFFCu, 0xFFFFFFFCu}; /* indices wrap mid-test */
    CHECK(deck_ring_get(&r) == -1);
    for (unsigned round = 0; round < 3; round++) {
        for (unsigned i = 0; i < 8; i++) {
            CHECK(deck_ring_put(&r, (uint8_t)(0xF8u + i)));
        }
        CHECK(!deck_ring_put(&r, 1) && deck_ring_used(&r) == 8);
        for (unsigned i = 0; i < 8; i++) {
            CHECK(deck_ring_get(&r) == (int)(0xF8u + i));
        }
        CHECK(deck_ring_get(&r) == -1);
    }
}

static void test_panel(void)
{
    char v[8];
    const char *t = "up=388 loops=998 app=x temp=35.8 rh=26 lux=326 pose=facedown moving=0";
    CHECK(deck_telem_get(t, "temp", v, sizeof v) && strcmp(v, "35.8") == 0);
    CHECK(deck_telem_get(t, "moving", v, sizeof v) && strcmp(v, "0") == 0);
    CHECK(deck_telem_get(t, "pose", v, sizeof v) && strcmp(v, "facedow") == 0); /* cut, terminated */
    CHECK(!deck_telem_get(t, "tem", v, sizeof v) && !deck_telem_get(t, "p", v, sizeof v));
    CHECK(!deck_telem_get("", "up", v, sizeof v) && !deck_telem_get("up", "up", v, sizeof v));

    deck_panel_line_t p[DECK_PANEL_ROWS];
    deck_link_status_t s;
    memset(&s, 0, sizeof s);
    deck_panel_build(&s, 1000, p);
    CHECK(strstr(p[0].text, "No board linked") != NULL && p[0].warn && !p[1].warn);

    s.up = true;
    strcpy(s.peer_board, "UNIHIKER K10");
    strcpy(s.peer_telem, t);
    s.rtt_ms = 3;
    s.up_since_ms = 1000;
    s.last_rx_ms = s.telem_ms = 272000;
    deck_panel_build(&s, 274000, p);
    CHECK(strcmp(p[0].text, "UNIHIKER K10       linked 4:33") == 0 && !p[0].warn);
    CHECK(strcmp(p[1].text, "Temp  35.8 C     Humidity  26%") == 0);
    CHECK(strcmp(p[2].text, "Light 326 lux         facedown") == 0);
    CHECK(strcmp(p[3].text, "Link  3 ms            errors 0") == 0 && !p[3].warn);
    CHECK(strcmp(p[4].text, "Data  2 s old      uptime 6:30") == 0);

    s.rx_errors = 1;
    s.last_error_ms = 270000;
    deck_panel_build(&s, 274000, p);
    CHECK(p[3].warn);
    s.telem_ms = s.last_rx_ms = 400000;
    deck_panel_build(&s, 401000, p);
    CHECK(!p[3].warn); /* an old error stops being news */

    deck_panel_build(&s, 400000 + DECK_PANEL_STALE_MS, p);
    CHECK(p[1].warn && strstr(p[1].text, "35.8") == NULL && strstr(p[1].text, "--") != NULL);
    s.up = false;
    deck_panel_build(&s, 410000, p);
    CHECK(strstr(p[0].text, "LOST 0:10") != NULL && p[0].warn && strstr(p[2].text, "326") == NULL);

    memset(s.peer_board, 'B', sizeof s.peer_board - 1); /* nothing overflows the width */
    strcpy(s.peer_telem, "up=4294967295 temp=123456789012 rh=123456789012 lux=99999999999 pose=abcdefghijklmnop");
    s.up = true;
    s.rtt_ms = s.rx_errors = 0xFFFFFFFFu;
    s.telem_ms = 410000;
    deck_panel_build(&s, 411000, p);
    for (int i = 0; i < DECK_PANEL_ROWS; i++) {
        CHECK(strlen(p[i].text) == DECK_PANEL_COLS);
    }
}

int main(void)
{
    test_event_queue();
    test_app_switching();
    test_long_press_goes_home();
    test_shell();
    test_shell_register();
    test_telemetry();
    test_intents();
    test_time();
    test_link_framing();
    test_link_session();
    test_log();
    test_ring();
    test_panel();
    printf("%d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}

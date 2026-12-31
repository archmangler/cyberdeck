/* Host unit tests for the DeckOS core. Uses its own fake port and app table. */
#include <stdio.h>
#include <string.h>

#include "deck.h"
#include "deck_link.h"
#include "deck_port.h"
#include "deck_power.h"
#include "deck_crypto.h"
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
static uint8_t my_key[32], peer_key[32];
static bool my_key_set, peer_key_set, console_local = true, good_random = true;
static bool key_load(uint8_t *k, const uint8_t *from, bool set)
{
    memcpy(k, from, 32);
    return set;
}
static bool key_save(const uint8_t *k, uint8_t *to, bool *set)
{
    *set = k != NULL;
    if (k != NULL) {
        memcpy(to, k, 32);
    }
    return true;
}
bool deck_port_key_load(uint8_t k[32]) { return key_load(k, my_key, my_key_set); }
bool deck_port_key_save(const uint8_t *k) { return key_save(k, my_key, &my_key_set); }
bool peer_port_key_load(uint8_t k[32]) { return key_load(k, peer_key, peer_key_set); }
bool peer_port_key_save(const uint8_t *k) { return key_save(k, peer_key, &peer_key_set); }
bool deck_port_random(uint8_t *b, size_t n)
{
    static uint32_t count;
    count++;
    for (size_t i = 0; i < n; i++) {
        b[i] = (uint8_t)(i < 4 ? count >> (8 * i) : 0xA5);
    }
    return good_random;
}
bool deck_port_console_local(void) { return console_local; }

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

static int hushes;
static bool hush(const char *intent)
{
    hushes += strcmp(intent, "hush") == 0;
    return strcmp(intent, "hush") == 0;
}
static bool alarm_intent(const char *intent, char *msg, size_t len)
{
    snprintf(msg, len, "alarm");
    return strcmp(intent, "alert sound") == 0;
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
    uint32_t logged = deck_log_total(), frames_out = deck_link_status()->tx_frames;
    deck_link_set_quiet_intent(hush);
    CHECK(deck_link_send_intent("hush"));
    wire_deliver();
    CHECK(hushes == 1);
    CHECK(deck_log_total() == logged && deck_link_status()->tx_frames == frames_out + 1); /* no answer */
    CHECK(deck_link_send_intent("lights off"));
    wire_deliver();
    wire_deliver();
    CHECK(hushes == 1 && deck_log_total() > logged);
    deck_link_set_quiet_intent(NULL);
    deck_intent_set_extra(alarm_intent);
    char im[40];
    CHECK(deck_intent_run("alert sound", im, sizeof im) && strcmp(im, "alarm") == 0);
    CHECK(!deck_intent_run("alert nothing", im, sizeof im) && strstr(im, "unknown intent") != NULL);
    deck_intent_set_extra(NULL);
    CHECK(!deck_intent_run("alert sound", im, sizeof im));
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
    CHECK(strcmp(p[3].text, "Link  3 ms open          err 0") == 0 && !p[3].warn);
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

static size_t unhex(const char *s, uint8_t *out)
{
    size_t n = 0;
    for (; s[0] != '\0' && s[1] != '\0'; s += 2) {
        unsigned v;
        sscanf(s, "%2x", &v);
        out[n++] = (uint8_t)v;
    }
    return n;
}

static void test_crypto(void)
{
    uint8_t want[64], got[32], key[32], nonce[12], aad[12], tag[16], data[114];
    deck_sha256("abc", 3, got);
    unhex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", want);
    CHECK(memcmp(got, want, 32) == 0);
    deck_hmac_sha256((const uint8_t *)"Jefe", 4, "what do ya want for nothing?", 28, got); /* RFC 4231 case 2 */
    unhex("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", want);
    CHECK(memcmp(got, want, 32) == 0);

    /* RFC 8439 section 2.8.2 */
    const char *text = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, "
                       "sunscreen would be it.";
    for (int i = 0; i < 32; i++) {
        key[i] = (uint8_t)(0x80 + i);
    }
    unhex("070000004041424344454647", nonce);
    unhex("50515253c0c1c2c3c4c5c6c7", aad);
    CHECK(strlen(text) == sizeof data);
    memcpy(data, text, sizeof data);
    deck_aead_seal(key, nonce, aad, 12, data, sizeof data, tag);
    unhex("d31a8d34648e60db7b86afbc53ef7ec2", want);
    CHECK(memcmp(data, want, 16) == 0);
    unhex("1ae10b594f09e26a7e902ecbd0600691", want);
    CHECK(memcmp(tag, want, 16) == 0);
    aad[0] ^= 1;
    CHECK(!deck_aead_open(key, nonce, aad, 12, data, sizeof data, tag));
    aad[0] ^= 1;
    CHECK(deck_aead_open(key, nonce, aad, 12, data, sizeof data, tag) && memcmp(data, text, sizeof data) == 0);
}

/* ---- two boards: deck_link.c as it is, and a second copy (peer_link.c) ---- */

void peer_link_init(void);
void peer_link_attach(deck_link_write_fn write, void *ctx, const char *name);
void peer_link_rx(const uint8_t *data, size_t len);
void peer_link_tick(uint32_t now);
bool peer_link_send_intent(const char *intent);
const deck_link_status_t *peer_link_status(void);

typedef struct {
    uint8_t d[4096];
    size_t n;
} pipe_t;
static pipe_t to_me, to_peer;
static void pipe_write(const uint8_t *d, size_t n, void *ctx)
{
    pipe_t *p = ctx;
    CHECK(p->n + n <= sizeof p->d);
    memcpy(p->d + p->n, d, n);
    p->n += n;
}
static void deliver(void)
{
    pipe_t a = to_me, b = to_peer;
    to_me.n = to_peer.n = 0;
    deck_link_rx(a.d, a.n);
    peer_link_rx(b.d, b.n);
}
static void both(uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += 100) {
        fake_ms += 100;
        deck_link_tick(fake_ms);
        peer_link_tick(fake_ms);
        deliver();
    }
    deliver();
}
static void plug_in(void)
{
    to_me.n = to_peer.n = 0;
    deck_link_attach(pipe_write, &to_peer, "a");
    peer_link_attach(pipe_write, &to_me, "b");
}
static void shell(const char *cmd)
{
    char line[DECK_SHELL_LINE_LEN];
    snprintf(line, sizeof line, "%s", cmd);
    clear_out();
    deck_shell_exec(line);
}
#define UP() (deck_link_status()->up && peer_link_status()->up)

static int slept, told_ok, told_no;
static void fake_sleep(void) { slept++; }
static void power_told(bool ok, const char *msg) { (void)msg; told_ok += ok; told_no += !ok; }
static void ticks(uint32_t ms) /* the power timer only: the link stands still */
{
    for (uint32_t t = 0; t < ms; t += 100) {
        fake_ms += 100;
        deck_power_tick();
    }
}
static void test_power(bool secured)
{
    static deck_power_t p = {.sleep = fake_sleep, .done = power_told, .wake_hint = "press to wake", .obey_peer = true};
    deck_power_init(&p);
    slept = told_ok = told_no = 0;
    CHECK(deck_link_status()->up && deck_link_status()->secured == secured);

    /* asked by the peer: only over a secured link, and it gets an answer first */
    CHECK(peer_link_send_intent("power down"));
    deliver();
    CHECK(deck_power_pending() == secured && told_ok == secured && to_peer.n > 0);
    ticks(DECK_POWER_WAIT_MS - 100);
    CHECK(slept == 0);
    ticks(200);
    CHECK(slept == secured && !deck_power_pending());
    deliver();
    char m[64];
    p.obey_peer = false;
    CHECK(!deck_intent_run("power down", m, sizeof m) && strstr(m, "does not") != NULL && !deck_power_pending());
    p.obey_peer = true;

    /* this board alone needs nobody */
    slept = told_ok = told_no = 0;
    shell("power");
    CHECK(strstr(out, "usage") != NULL && !deck_power_pending());
    shell("power down");
    CHECK(deck_power_pending() && strstr(out, "press to wake") != NULL && !deck_power_down(false));
    ticks(DECK_POWER_WAIT_MS + 100);
    CHECK(slept == 1 && told_ok == 1);

    /* both: the other one first */
    slept = told_ok = told_no = 0;
    to_peer.n = 0;
    shell("power down all");
    CHECK(deck_power_pending() == secured && told_no == !secured && (to_peer.n > 0) == secured);
    to_peer.n = 0; /* not delivered: here both boards would share one state */
    if (secured) {
        CHECK(!deck_power_ack(true, "lights on")); /* a late answer to something else */
        ticks(DECK_POWER_ACK_MS - 200);
        CHECK(slept == 0 && deck_power_ack(true, "powering down") && told_ok == 1);
        ticks(DECK_POWER_WAIT_MS + 100);
        CHECK(slept == 1);
        CHECK(deck_power_down(true) && deck_power_ack(false, "no") && told_no == 1); /* refused */
        ticks(5000);
        CHECK(deck_power_down(true));
        ticks(DECK_POWER_ACK_MS + 100); /* silence */
        CHECK(told_no == 2 && !deck_power_pending() && !deck_power_ack(true, "powering down"));
        ticks(5000);
        CHECK(slept == 1);
        to_peer.n = 0;
    }
    plug_in();
    both(1500);
}

static void test_secure_link(void)
{
    const deck_link_status_t *me = deck_link_status(), *peer = peer_link_status();
    deck_event_t ev;
    deck_link_set_intent_ack_handler(NULL);
    deck_link_init();

    /* both open: as before */
    plug_in();
    both(500);
    CHECK(UP() && !me->secured && !peer->secured);
    test_power(false);
    CHECK(UP());

    /* key made here, typed there; the shown line is what set accepts */
    shell("link key gen");
    const char *shown = strstr(out, "link key set ");
    CHECK(shown != NULL && my_key_set && me->secured);
    char line[DECK_SHELL_LINE_LEN];
    snprintf(line, sizeof line, "%.77s", shown);
    uint8_t typed[32];
    CHECK(unhex(line + 13, typed) == 32 && memcmp(typed, my_key, 32) == 0);

    /* one side only: no link, either way round */
    uint32_t refused = me->rejected, theirs = peer->rejected;
    both(8000);
    CHECK(!me->up && !peer->up && me->rejected > refused && peer->rejected > theirs);

    /* a different key: no link */
    memset(peer_key, 0x11, 32);
    peer_key_set = true;
    peer_link_init();
    refused = me->rejected;
    both(3000);
    CHECK(!me->up && !peer->up && me->rejected > refused);

    /* the same key: up, and it stays up */
    memcpy(peer_key, my_key, 32);
    peer_link_init();
    refused = me->rejected;
    theirs = peer->rejected;
    both(1500);
    CHECK(UP() && me->secured && peer->secured && me->rtt_ms <= 200);
    test_power(true);
    CHECK(UP() && me->secured);
    refused = me->rejected;
    theirs = peer->rejected;
    both(20000);
    CHECK(UP() && me->rejected == refused && peer->rejected == theirs && me->peer_telem[0] == 'u');

    /* messages work and are not readable on the wire */
    leds[0] = false;
    CHECK(peer_link_send_intent("lights on"));
    bool plain = false;
    for (size_t i = 0; i + 6 <= to_me.n; i++) {
        plain = plain || memcmp(to_me.d + i, "lights", 6) == 0;
    }
    CHECK(!plain && to_me.n > 0);
    pipe_t recorded = to_me;
    deliver();
    CHECK(leds[0]);

    /* the same message again is refused */
    leds[0] = false;
    deck_link_rx(recorded.d, recorded.n);
    CHECK(!leds[0] && me->rejected == refused + 1);

    /* changed on the way, with the checksum put right again */
    CHECK(peer_link_send_intent("lights on"));
    uint8_t f[DECK_LINK_MAX_FRAME], w[DECK_LINK_MAX_WIRE];
    size_t n = deck_link_cobs_decode(to_me.d, to_me.n - 1, f, sizeof f);
    CHECK(n > 25);
    for (size_t at = 1; at < n - 2; at++) { /* any byte after the version */
        uint8_t g[DECK_LINK_MAX_FRAME];
        memcpy(g, f, n);
        g[at] ^= 0x04;
        uint16_t crc = deck_link_crc16(g, n - 2);
        g[n - 2] = (uint8_t)crc;
        g[n - 1] = (uint8_t)(crc >> 8);
        size_t wn = deck_link_cobs_encode(g, n, w, sizeof w - 1);
        w[wn++] = 0;
        refused = me->rejected;
        deck_link_rx(w, wn);
        if (at == 1) {
            /* the type byte: a data frame posing as another type fails too */
            CHECK(me->rejected == refused + 1);
        }
        CHECK(!leds[0]);
    }
    deliver(); /* the genuine one still gets through */
    CHECK(leds[0] && UP());

    /* an open command is refused by a secured board */
    leds[0] = false;
    const uint8_t cmd[] = {1, DECK_LINK_CMD, 0, 'l', 'e', 'd', ' ', '0', ' ', 'o', 'n', 0, 0};
    memcpy(f, cmd, sizeof cmd);
    uint16_t crc = deck_link_crc16(f, 11);
    f[11] = (uint8_t)crc;
    f[12] = (uint8_t)(crc >> 8);
    n = deck_link_cobs_encode(f, 13, w, sizeof w - 1);
    w[n++] = 0;
    refused = me->rejected;
    deck_link_rx(w, n);
    CHECK(!leds[0] && me->rejected == refused + 1);

    /* a message to me bounced back at its sender is refused */
    both(4000);
    CHECK(peer_link_send_intent("lights on"));
    theirs = peer->rejected;
    peer_link_rx(to_me.d, to_me.n);
    CHECK(peer->rejected == theirs + 1);
    to_me.n = 0;

    /* record a whole conversation from its start, restart one side, play it back:
     * no link and no action, though the key is right */
    plug_in();
    static uint8_t tape[8192];
    size_t taped = 0;
    for (int i = 0; i < 20; i++) {
        fake_ms += 100;
        deck_link_tick(fake_ms);
        peer_link_tick(fake_ms);
        if (i == 15) {
            CHECK(UP() && peer_link_send_intent("lights on"));
        }
        CHECK(taped + to_me.n <= sizeof tape);
        memcpy(tape + taped, to_me.d, to_me.n);
        taped += to_me.n;
        deliver();
    }
    CHECK(leds[0]);
    leds[0] = false;
    to_me.n = to_peer.n = 0;
    deck_link_attach(pipe_write, &to_peer, "a"); /* restart; the peer is gone */
    for (int i = 0; i < 3; i++) {
        fake_ms += 1000;
        deck_link_tick(fake_ms);
        deck_link_rx(tape, taped);
        CHECK(!me->up && !leds[0]);
        to_peer.n = 0;
    }
    /* played at a live link, the old hellos do not disturb it for long */
    plug_in();
    both(1500);
    CHECK(UP());
    deck_link_rx(tape, taped);
    both(3000);
    CHECK(UP() && !leds[0]);

    /* one side restarts and the other has not noticed: back within seconds */
    peer_link_attach(pipe_write, &to_me, "b");
    both(1500);
    CHECK(UP());
    both(10000);
    CHECK(UP());

    /* a frame that arrives just after the main loop read the clock is not a timeout */
    fake_ms += 2;
    CHECK(peer_link_send_intent("lights off"));
    deliver();
    deck_link_tick(fake_ms - 1);
    CHECK(UP());

    /* lost messages at any point of the handshake heal by themselves */
    for (unsigned lose = 0; lose < 64; lose++) {
        plug_in();
        for (unsigned i = 0; i < 6; i++) {
            fake_ms += 500;
            deck_link_tick(fake_ms);
            peer_link_tick(fake_ms);
            if (lose & (1u << i)) {
                if (i % 2) {
                    to_me.n = 0;
                } else {
                    to_peer.n = 0;
                }
            }
            deliver();
        }
        both(9000);
        CHECK(UP());
    }

    /* our own hellos coming back (TX wired to RX) are not a peer */
    to_me.n = to_peer.n = 0;
    deck_link_attach(wire_write, NULL, "loop");
    wire_len = 0;
    for (int i = 0; i < 5; i++) {
        fake_ms += 1000;
        deck_link_tick(fake_ms);
        wire_deliver();
    }
    CHECK(!me->up);

    /* the self-test runs open even with a key */
    deck_link_set_self_test(true);
    deck_link_attach(wire_write, NULL, "loop");
    deck_link_tick(fake_ms);
    wire_deliver();
    CHECK(me->up && !me->secured);

    /* key commands: refused for a peer's command and over the network */
    uint8_t before[32];
    memcpy(before, my_key, 32);
    CHECK(deck_link_run("link key clear"));
    wire_deliver();
    CHECK(my_key_set);
    deck_link_set_self_test(false);
    console_local = false;
    shell("link key gen");
    CHECK(strstr(out, "USB console") != NULL && memcmp(before, my_key, 32) == 0);
    console_local = true;
    good_random = false;
    shell("link key gen");
    CHECK(strstr(out, "randomness") != NULL && memcmp(before, my_key, 32) == 0);
    good_random = true;
    shell("link key set 1234");
    CHECK(memcmp(before, my_key, 32) == 0);
    shell("link key"); /* shows an id, never the key */
    CHECK(strstr(out, "key id") != NULL);
    char hex[9];
    snprintf(hex, sizeof hex, "%02x%02x%02x%02x", my_key[0], my_key[1], my_key[2], my_key[3]);
    CHECK(strstr(out, hex) == NULL);
    shell("log all");
    CHECK(strstr(out, "gen") == NULL && strstr(out, "key changed") != NULL);
    shell("link key clear");
    CHECK(!my_key_set);
    deck_link_detach();
    while (deck_event_pop(&ev)) {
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
    test_crypto();
    test_secure_link();
    printf("%d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}

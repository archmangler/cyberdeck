/* Host test for listen/deck_listen.c: made-up sounds, turned into the one-bit
 * stream a digital microphone gives, on a fake clock. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "deck.h"
#include "deck_link.h"
#include "deck_listen.h"
#include "deck_port.h"

static int checks, failed;
#define CHECK(x) do { checks++; if (!(x)) { failed++; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)

const deck_app_t *const deck_apps[] = {NULL};
static double now_s = 1;
static char out[8000];
static size_t out_len;
const char *deck_port_board_name(void) { return "test"; }
uint32_t deck_port_cpu_hz(void) { return 0; }
uint32_t deck_port_millis(void) { return (uint32_t)(now_s * 1000); }
uint32_t deck_port_micros(void) { return 0; }
void deck_port_write(const char *s, size_t n)
{
    if (out_len + n < sizeof out) { memcpy(out + out_len, s, n); out_len += n; out[out_len] = 0; }
}
int deck_port_getc(void) { return -1; }
unsigned deck_port_led_count(void) { return 0; }
void deck_port_led_set(unsigned i, bool on) { (void)i; (void)on; }
bool deck_port_led_get(unsigned i) { (void)i; return false; }
void deck_port_poll(void) { }
void deck_port_idle(void) { }
void deck_port_reboot(void) { }
bool deck_port_key_load(uint8_t k[32]) { (void)k; return false; }
bool deck_port_key_save(const uint8_t *k) { (void)k; return true; }
bool deck_port_console_local(void) { return true; }
bool deck_port_random(uint8_t *b, size_t n) { while (n--) *b++ = (uint8_t)rand(); return true; }

/* ------------------------------------------------- sounds, at 192 kHz */

typedef double (*sound_t)(double t);
static double noise(void) { return (double)rand() / RAND_MAX * 2 - 1; }
static double room_level = 0.002;
static double tone(double hz, double t, double a) { return a * sin(2 * M_PI * hz * t); }

static double quiet(double t) { (void)t; return 0; }
static double knock(double t) { return t < 1 ? 0 : 0.3 * exp(-(t - 1) * 60) * sin(2 * M_PI * 400 * t); }
static double clap(double t) { return t < 1 ? 0 : 0.4 * exp(-(t - 1) * 80) * noise(); }
static double talk_far(double t) { return 0.001 * sin(2 * M_PI * 300 * t) * (1 + sin(2 * M_PI * 3 * t)); }
/* Talk as measured on the board: syllables 20 to 30 dB above the pauses. */
static double chat(double t)
{
    double syl = pow(fabs(sin(2 * M_PI * 2.1 * t)), 3) * (0.25 + 0.75 * fabs(sin(2 * M_PI * 0.23 * t)));
    return fmod(t, 3.7) > 3 ? 0 : 0.004 * syl * (sin(2 * M_PI * 1300 * t) + sin(2 * M_PI * 2100 * t));
}
static double chat_clap(double t) { return chat(t) + clap(t); }
static double fan(double t) { return t < 1 ? 0 : 0.05 * noise(); }
static double fade_in(double t) { return 0.03 * noise() * (t < 40 ? pow(10, -(40 - t) / 20) : 1); }
static double whine(double t) { return tone(19200, t, 0.004); }
static double drift(double t) { return 0.004 * sin(2 * M_PI * (18500 * t + 40 * t * t)); } /* 80 Hz/s */
static double wobble(double t) { return tone(18900, t, 0.004) * (0.55 + 0.45 * sin(2 * M_PI * 0.7 * t)); }
static double phase;
static double fsk(double t, const double *hz, int n, double sym, double a)
{
    static const int seq[] = {0, 3, 1, 2, 0, 1, 3, 2, 2, 0, 3, 1};
    phase += 2 * M_PI * hz[seq[(int)(t / sym) % 12] % n] / 192000;
    return a * sin(phase);
}
static double beacon4(double t) { static const double f[] = {18000, 18400, 18800, 19200}; return fsk(t, f, 4, 0.1, 0.002); }
static double beacon_fast(double t) { static const double f[] = {19000, 19500, 20000, 20500}; return fsk(t, f, 4, 0.035, 0.002); }
static double beacon_slow(double t) { static const double f[] = {18200, 19800}; return fsk(t, f, 2, 0.6, 0.002); }
static double beacon_close(double t) { static const double f[] = {18500, 18700}; return fsk(t, f, 2, 0.1, 0.002); }
static double beacon_ook(double t) { return fmod(t, 0.4) < 0.18 ? tone(19000, t, 0.003) : 0; }
static double beacon_tv(double t) { return beacon4(t) + talk_far(t) * 40 + 0.02 * sin(2 * M_PI * 3000 * t); }
static double masked(double t) { return tone(17545, t, 0.008) + (t < 12 ? 0 : beacon4(t)); } /* a louder whine */
static double beacon_faint(double t) { return beacon4(t) * 0.1; } /* 20 dB weaker: about -74 dB */
static double at_f;
static double at_hz(double t) { return tone(at_f, t, 0.5); }
static double keys(double t)
{
    static double f[6], a[6];
    static int last = -1;
    int k = (int)(t * 25);
    if (k != last) { last = k; for (int i = 0; i < 6; i++) { f[i] = 6000 + rand() % 16000; a[i] = rand() % 3 ? 0.02 : 0; } }
    double u = t * 25 - k, s = 0;
    for (int i = 0; i < 6; i++) s += a[i] * exp(-u * 3) * sin(2 * M_PI * f[i] * t);
    return s;
}
static double hiss(double t) { (void)t; return 0.05 * noise(); }

/* ---------------------------------------------- the made-up microphone */

static sound_t sound = quiet;
static double sound_t0;
static int starts, stops;
static bool running, broken, lose;
static uint8_t fifo[1 << 17];
static size_t fifo_n;
static double i1, i2, s_prev, s_cur;

static void make(double seconds) /* second-order one-bit modulator */
{
    int n = (int)(seconds * 192000 + 0.5);
    for (int i = 0; i < n; i++) {
        double t = now_s - sound_t0 + (double)i / 192000;
        s_prev = s_cur;
        s_cur = sound(t) + room_level * noise() + 0.02; /* real ones have an offset too */
        for (int b = 0; b < 2; b++) {
            uint8_t v = 0;
            for (int k = 0; k < 8; k++) {
                double x = s_prev + (s_cur - s_prev) * (b * 8 + k) / 16;
                double q = i2 >= 0 ? 1 : -1;
                i1 += x - q;
                i2 += i1 - 2 * q;
                v |= (uint8_t)((q > 0) << k);
            }
            if (running && fifo_n < sizeof fifo) fifo[fifo_n++] = v;
        }
    }
}
static bool m_start(void) { starts++; running = !broken; fifo_n = 0; return running; }
static void m_stop(void) { stops++; running = false; }
static size_t m_read(uint8_t *p, size_t max)
{
    if (lose) { lose = false; return DECK_LISTEN_GAP; }
    size_t n = fifo_n < max ? fifo_n : max;
    memcpy(p, fifo, n);
    memmove(fifo, fifo + n, fifo_n - n);
    fifo_n -= n;
    return n;
}
static const deck_listen_mic_t MIC = {m_start, m_stop, m_read};
static int sounds, beacons;
static void alert(deck_listen_alert_t w) { if (w == DECK_LISTEN_SOUND) sounds++; else beacons++; }

static double hush_from = -1, hush_to = -1; /* the K10 speaking, relative to the sound */
static void play(sound_t s, double seconds)
{
    sound = s;
    sound_t0 = now_s;
    phase = 0;
    double next_hush = hush_from;
    for (double end = now_s + seconds; now_s < end;) {
        make(0.01);
        now_s += 0.01;
        if (hush_from >= 0 && now_s - sound_t0 >= next_hush && now_s - sound_t0 < hush_to) {
            deck_listen_hush();
            next_hush += 0.4;
        }
        deck_listen_tick();
    }
    sound = quiet;
}
static const char *cmd(const char *s)
{
    char line[96];
    out_len = 0;
    out[0] = 0;
    snprintf(line, sizeof line, "%s", s);
    deck_shell_exec(line);
    return out;
}
static int logged(const char *s)
{
    int n = 0;
    for (uint32_t i = deck_log_first(); i < deck_log_total(); i++) n += strstr(deck_log_get(i)->text, s) != NULL;
    return n;
}
/* From a fresh start, does this set off the detectors? Returns trips * 10 + beacons. */
static int heard(sound_t s, double seconds)
{
    cmd("listen tripwire off");
    cmd("listen beacon off");
    cmd("listen tripwire on");
    cmd("listen beacon on");
    sounds = beacons = 0;
    play(quiet, 4);
    CHECK(sounds == 0 && beacons == 0);
    play(s, seconds);
    return sounds * 10 + beacons;
}

int main(int argc, char **argv)
{
    int part = argc > 1 ? atoi(argv[1]) : 0;
    const deck_listen_status_t *st = deck_listen_status();
    deck_listen_init(&MIC, alert);

    if (part == 0 || part == 1) { /* on, off and what it says about itself */
        play(quiet, 1);
        CHECK(starts == 0 && !st->live);
        CHECK(strstr(cmd("listen"), "microphone off, tripwire off, beacon off"));
        cmd("listen tripwire on");
        CHECK(starts == 1 && st->live && st->tripwire && !st->beacon);
        cmd("listen beacon on");
        CHECK(starts == 1 && st->beacon);
        cmd("listen tripwire off");
        CHECK(st->live && stops == 0);
        play(knock, 3);
        CHECK(sounds == 0);
        cmd("listen beacon off");
        CHECK(!st->live && stops == 1 && logged("microphone off") == 1);
        cmd("listen meter 3");
        CHECK(st->live);
        out_len = 0;
        play(whine, 3.5);
        CHECK(!st->live && stops == 2 && strstr(out, "meter done"));
        CHECK(strstr(out, "tone 192") || strstr(out, "tone 191"));
        cmd("listen meter 2");
        out_len = 0;
        play(quiet, 2.5);
        CHECK(strstr(out, "no tone"));
        CHECK(strstr(cmd("listen beacon maybe"), "usage") && strstr(cmd("listen sens 0"), "usage") && !st->live);
        broken = true;
        cmd("listen beacon on");
        CHECK(!st->live && !st->beacon && logged("failed to start") == 1);
        broken = false;

        /* levels: a tone at half scale is -6 dB */
        cmd("listen beacon on");
        for (double f = 17600; f <= 20900; f += 550) {
            at_f = f;
            play(at_hz, 0.3);
            CHECK(fabs(st->tone_hz - f) < 30 && fabs(st->tone_db + 6) < 1);
        }
        /* lost samples are counted and set nothing off */
        sounds = beacons = 0;
        cmd("listen tripwire on");
        play(quiet, 4);
        for (int i = 0; i < 20; i++) { lose = true; play(quiet, 0.1); }
        CHECK(st->gaps == 20 && sounds == 0 && beacons == 0);
        cmd("listen tripwire off");
        cmd("listen beacon off");
    }
    if (part == 0 || part == 2) { /* tripwire */
        CHECK(heard(knock, 3) == 10);
        CHECK(logged("tripwire: loud sound, +") == 1);
        CHECK(heard(clap, 3) == 10);
        CHECK(heard(talk_far, 10) == 0);
        CHECK(heard(fan, 20) == 10); /* once, then it is the usual level */
        CHECK(heard(fade_in, 45) == 0);
        room_level = 0.0001;         /* talk sets it off when it starts, if at all */
        CHECK(heard(chat, 8) % 10 == 0);
        sounds = 0;
        play(chat, 40);
        CHECK(sounds == 0);
        play(chat_clap, 3);
        CHECK(sounds == 1);
        room_level = 0.02;           /* a noisy room hides a faint knock, not a clap */
        CHECK(heard(clap, 3) == 10);
        room_level = 0.002;
        cmd("listen sens 9");
        int loud = heard(talk_far, 5);
        cmd("listen sens 5");
        CHECK(loud >= 10);
    }
    if (part == 0 || part == 3) { /* the K10's own voice */
        hush_from = 1.1; hush_to = 5;     /* the announcement comes 100 ms late */
        CHECK(heard(knock, 6) == 0 && st->muted == 2); /* once in the quiet before it, too */
        hush_from = 0; hush_to = 0.5;     /* long over when it knocks: 0.4 + 1 s */
        CHECK(heard(knock, 1.2) == 0);
        hush_from = -1;
        sounds = 0;
        play(quiet, 2);
        play(knock, 2);
        CHECK(sounds == 1);
        hush_from = 0; hush_to = 1000;    /* held down on purpose */
        CHECK(heard(quiet, 121) == 0);
        CHECK(logged("muted too long") == 1);
        sounds = 0;
        play(knock, 3);
        CHECK(sounds == 1);
        hush_from = -1;
    }
    if (part == 0 || part == 4) { /* beacons */
        CHECK(heard(beacon4, 5) == 1);
        CHECK(logged("ultrasonic beacon, near 1") == 1);
        CHECK(heard(beacon_fast, 5) == 1);
        CHECK(heard(beacon_slow, 6) == 1);
        CHECK(heard(beacon_ook, 5) == 1);
        CHECK(heard(beacon_close, 5) == 1);
        CHECK(heard(beacon_tv, 5) % 10 == 1);
        CHECK(heard(masked, 18) == 1);
        room_level = 0.0002;
        CHECK(heard(beacon_faint, 5) == 1);
        room_level = 0.002;
        play(quiet, 38);
        CHECK(logged("beacon gone") == 1);
    }
    if (part == 0 || part == 5) { /* not beacons */
        CHECK(heard(whine, 20) == 0);
        CHECK(heard(masked, 11.9) == 0);
        CHECK(logged("steady 19.2 kHz tone, not a beacon") == 1);
        CHECK(heard(drift, 25) == 0);
        CHECK(heard(wobble, 15) == 0);
        CHECK(heard(keys, 20) % 10 == 0);
        CHECK(heard(hiss, 15) % 10 == 0);
        CHECK(heard(quiet, 60) == 0);
    }
    printf("part %d: %d listening checks, %d failed\n", part, checks, failed);
    return failed != 0;
}

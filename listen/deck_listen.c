/* Sound tripwire and beacon detector.
 *
 * The microphone gives 3.072 million one-bit samples a second. A table-driven
 * filter turns every 32 of them into one sample at 96 kHz; a 1024-point
 * spectrum every 5.3 ms then feeds both detectors. All of it is done in steps of
 * a fraction of a millisecond, so that the main loop keeps its pace.
 *
 * Tripwire: 200 Hz to 8 kHz suddenly much louder than the room usually is.
 * Sounds the K10 makes itself are announced over the deck link and ignored.
 *
 * Beacon: a clear tone from 17.5 to 21 kHz that keeps jumping between pitches
 * or switching on and off, as beacons do to carry an ID. A steady or drifting
 * whine (chargers, lamps) and broadband noise (keys, hiss) do not count.
 * Beacons that hide in wideband noise or use very short pulses are missed.
 *
 * Shell:
 *   listen                          state and levels
 *   listen tripwire on | off
 *   listen beacon on | off          no time limit
 *   listen sens <1-9>               tripwire sensitivity, 5 at reset
 *   listen meter [seconds]          strongest high tone, once a second */
#include "deck_listen.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "deck.h"
#include "deck_link.h"
#include "deck_port.h"

#define PI_F 3.14159265f
#define FS 96000.0f
#define DECIM 4u            /* bytes per output sample: 32 bits */
#define TAPS 48u            /* filter length in bytes: 384 bits */
#define N 1024u             /* spectrum size: 93.75 Hz per bin */
#define HOP 512u
#define HOP_MS (1000.0f * (float)HOP / FS)
#define BIN(hz) (((hz) * 2u * N / 96000u + 1u) / 2u)
#define CHUNK 256u          /* microphone bytes per step: 0.7 ms of sound */
#define BUDGET_US 500u      /* no new step after this long in one tick */
#define MAX_STEPS 400       /* the same, where there is no microsecond clock */

#define SETTLE_MS 3000u     /* the microphone's own start-up, and the room */
#define MIN_LEVEL_DB (-70.0f)
#define TRIP_WAIT_MS 250u   /* time for the K10 to say "that was me" */
#define TRIP_EVERY_MS 5000u
#define HUSH_MS 1000u
#define HUSH_MAX_MS 120000u /* nobody may hold the tripwire deaf for longer */
#define HUSH_REST_MS 10000u

#define LO BIN(17500u)
#define HI BIN(21000u)
#define BAND (HI - LO + 1u)
#define TONE_DB 12.0f       /* above the band's middle level */
#define TONE_FLOOR_DB (-95.0f)
#define RUN 4u              /* hops a pitch must hold to count */
#define JUMP_BINS 2
#define CHANGES 4u          /* pattern changes ... */
#define WINDOW_MS 4000u     /* ... within this long */
#define BEACON_GONE_MS 30000u
#define STEADY_MS 5000u
#define STEADY_EVERY_MS 600000u

static const deck_listen_mic_t *mic;
static void (*on_alert)(deck_listen_alert_t);
static deck_listen_status_t st;
static unsigned sens = 5;
static uint32_t live_ms;
static uint32_t load_ms, load_us; /* since when, and the time spent since */
static uint32_t meter_until, meter_next;
static bool metering;

/* ----------------------------------------------------- bits to samples */

static float lut[TAPS][256];
static uint8_t hist[TAPS];      /* newest bytes, as a ring */
static unsigned hist_at, in_group;
static float ring[N];           /* newest samples, as a ring */
static unsigned ring_at, fresh, stale; /* stale: spectra to skip, their samples are not all real */
static float window[N], cos_t[N / 2], sin_t[N / 2];
static float re[N], im[N], power[N / 2];
static float power_scale;

static float bessel0(float x)
{
    float sum = 1, term = 1;
    for (int k = 1; k < 25; k++) {
        term *= (x / (2 * (float)k)) * (x / (2 * (float)k));
        sum += term;
    }
    return sum;
}

static unsigned made; /* table steps done */
#define TABLE_STEPS (TAPS + TAPS + N / 32u)

/* One small step of the tables; false when there are none left. */
static bool tables(void)
{
    /* Kaiser-windowed low-pass: flat to 25 kHz, 80 dB down from 70 kHz, which
     * is what would fold back onto the bands we use. */
    static float h[TAPS * 8], total, w;
    const float n = TAPS * 8, fc = 48000.0f / (float)DECK_LISTEN_PDM_HZ, beta = 8.0f;
    if (made >= TABLE_STEPS) {
        return false;
    }
    if (made < TAPS) {
        for (unsigned i = made * 8; i < made * 8 + 8; i++) {
            float t = (float)i - (n - 1) / 2, r = 2 * t / (n - 1);
            h[i] = sinf(2 * PI_F * fc * t) / (PI_F * t) * bessel0(beta * sqrtf(1 - r * r));
            total += h[i];
        }
    } else if (made < 2 * TAPS) {
        unsigned b = made - TAPS;
        for (unsigned v = 0; v < 256; v++) {
            float s = 0;
            for (unsigned k = 0; k < 8; k++) {
                s += (v >> k & 1u) ? h[b * 8 + k] : -h[b * 8 + k];
            }
            lut[b][v] = s / total;
        }
    } else {
        for (unsigned i = (made - 2 * TAPS) * 32; i < (made - 2 * TAPS) * 32 + 32; i++) {
            float c = cosf(2 * PI_F * (float)i / (float)N);
            window[i] = 0.5f - 0.5f * c;
            w += window[i];
            if (i < N / 2) {
                cos_t[i] = c;
                sin_t[i] = -sinf(2 * PI_F * (float)i / (float)N);
            }
        }
        power_scale = 4.0f / (w * w) / 1.5f; /* a full-scale tone's three bins add up to 0 dB */
    }
    made++;
    return true;
}

static unsigned fft_step; /* of the spectrum being made, 0 = none */
#define FFT_DONE 12u

/* One step of a spectrum: 1 takes the samples, 2 to 11 are the ten passes,
 * the last also gives the power. True when it is ready. */
static bool spectrum(void)
{
    if (fft_step == 1) {
        float mean = 0;
        for (unsigned i = 0; i < N; i++) {
            mean += ring[i];
        }
        mean /= (float)N;
        for (unsigned i = 0, j = 0; i < N; i++) { /* in bit-reversed order */
            re[j] = (ring[(ring_at + i) % N] - mean) * window[i];
            im[j] = 0;
            unsigned m = N >> 1;
            while (m > 0 && (j & m)) {
                j ^= m;
                m >>= 1;
            }
            j |= m;
        }
    } else {
        unsigned half = 1u << (fft_step - 2), step = N / 2 / half;
        for (unsigned k = 0; k < half; k++) {
            float c = cos_t[k * step], s = sin_t[k * step];
            for (unsigned a = k; a < N; a += 2 * half) {
                unsigned b = a + half;
                float x = re[b] * c - im[b] * s, y = re[b] * s + im[b] * c;
                re[b] = re[a] - x;
                im[b] = im[a] - y;
                re[a] += x;
                im[a] += y;
            }
        }
    }
    if (++fft_step < FFT_DONE) {
        return false;
    }
    fft_step = 0;
    for (unsigned i = 0; i < N / 2; i++) {
        power[i] = (re[i] * re[i] + im[i] * im[i]) * power_scale;
    }
    return true;
}

/* Whole numbers only: the board's printf() has no %f. */
static int whole(float v) { return (int)(v < 0 ? v - 0.5f : v + 0.5f); }
static int tenth_khz(float hz) { return whole(hz / 100.0f); }

static float db(float p) { return 10.0f * log10f(p + 1e-14f); }

/* ---------------------------------------------------------- tripwire */

static struct {
    bool have_quiet, pending;
    float loudest;
    uint32_t pending_ms, last_ms;
    bool tripped;
    uint32_t hush_ms, hush_from_ms;
    bool hushed, refused;
} trip;

static bool hush_active(uint32_t now) { return trip.hushed && !trip.refused && now - trip.hush_ms < HUSH_MS; }

void deck_listen_hush(void)
{
    uint32_t now = deck_port_millis();
    if (!trip.hushed || now - trip.hush_ms >= HUSH_REST_MS) { /* a new round */
        trip.hush_from_ms = now;
        trip.refused = false;
    }
    if (!trip.refused && now - trip.hush_from_ms >= HUSH_MAX_MS) {
        trip.refused = true;
        if (st.tripwire) {
            deck_log(DECK_LOG_WARN, "MIC", "muted too long, listening again");
        }
    }
    st.muted += st.tripwire && !trip.refused && (!trip.hushed || now - trip.hush_ms >= HUSH_MS);
    trip.hushed = true;
    trip.hush_ms = now;
}

static float trip_margin(void) { return 32.0f - 2.5f * (float)sens; }

static void tripwire(uint32_t now)
{
    float p = 0;
    for (unsigned i = BIN(200u); i <= BIN(8000u); i++) {
        p += power[i];
    }
    st.level_db = db(p);
    if (hush_active(now)) {
        if (trip.pending) {
            trip.pending = false;
        }
        return; /* the K10's voice must not become the room's usual level */
    }
    if (!trip.have_quiet) {
        trip.have_quiet = true;
        st.quiet_db = st.level_db;
    }
    bool settled = now - live_ms >= SETTLE_MS;
    float over = st.level_db - st.quiet_db;
    if (st.tripwire && settled && over >= trip_margin() && st.level_db >= MIN_LEVEL_DB) {
        if (!trip.pending && (!trip.tripped || now - trip.last_ms >= TRIP_EVERY_MS)) {
            trip.pending = true;
            trip.pending_ms = now;
            trip.loudest = over;
        }
    }
    if (trip.pending && over > trip.loudest) {
        trip.loudest = over;
    }
    /* How loud the room's louder moments are: up in a second or two, down over
     * many, so that talk and its pauses do not count as sudden. */
    st.quiet_db += over * HOP_MS / (!settled ? 500.0f : over > 0 ? 1500.0f : 15000.0f);

    if (trip.pending && now - trip.pending_ms >= TRIP_WAIT_MS) {
        trip.pending = false;
        trip.tripped = true;
        trip.last_ms = now;
        st.trips++;
        deck_log(DECK_LOG_WARN, "MIC", "tripwire: loud sound, +%d dB", (int)(trip.loudest + 0.5f));
        if (on_alert != NULL) {
            on_alert(DECK_LISTEN_SOUND);
        }
    }
}

/* ------------------------------------------------------------ beacon */

static struct {
    int pitch;               /* the pitch now held or last held, in bins; 0 = none yet */
    float pitch_db;          /* its level */
    unsigned run;            /* hops the current candidate has held */
    int cand;
    unsigned silent;         /* hops since the held pitch was last heard */
    bool dropped;            /* it went away sharply */
    uint32_t change_ms[CHANGES]; /* the latest pattern changes */
    unsigned changes;
    float below;             /* recent loudest tone from 10 to 16 kHz */
    uint32_t steady_from_ms, steady_said_ms, last_ms;
    bool steady_said, active;
    unsigned whine, whine_gone; /* a steady tone being looked past, and hops since it stopped */
    float whine_power;
} bc;

static float three(unsigned i) { return power[i - 1] + power[i] + power[i + 1]; }

static int find_tone(void)
{
    float sorted[BAND];
    unsigned best = 0;
    /* Look past a whine for as long as it lasts, or it would hide a beacon. */
    if (bc.whine != 0) {
        bc.whine_gone = three(bc.whine) < bc.whine_power * 0.03f ? bc.whine_gone + 1u : 0;
        if (bc.whine_gone * HOP_MS > 1000.0f) {
            bc.whine = 0;
        }
    }
    for (unsigned i = LO; i <= HI; i++) {
        float p = power[i];
        unsigned k = i - LO;
        for (; k > 0 && sorted[k - 1] > p; k--) {
            sorted[k] = sorted[k - 1];
        }
        sorted[k] = p;
        if ((bc.whine == 0 || abs((int)i - (int)bc.whine) > 4) && (best == 0 || p > power[best])) {
            best = i;
        }
    }
    float tone = three(best), below = 0;
    for (unsigned i = BIN(10000u); i <= BIN(16000u); i++) {
        float p = three(i);
        below = p > below ? p : below;
    }
    /* Keys, crockery and hiss ring just below the band as well, now or a moment ago. */
    bc.below = below > bc.below * 0.98f ? below : bc.below * 0.98f;
    st.tone_hz = 0;
    st.tone_db = db(tone);
    if (st.tone_db < TONE_FLOOR_DB || st.tone_db - db(3 * sorted[BAND / 2]) < TONE_DB || tone < bc.below) {
        return 0;
    }
    float a = power[best - 1], c = power[best + 1];
    st.tone_hz = ((float)best + (c - a) / tone * 0.9f) * FS / (float)N;
    return (int)best;
}

static void change(uint32_t now)
{
    memmove(bc.change_ms, bc.change_ms + 1, sizeof bc.change_ms - sizeof bc.change_ms[0]);
    bc.change_ms[CHANGES - 1] = now;
    bc.changes += bc.changes < CHANGES;
    bc.steady_from_ms = now;
}

static void beacon(uint32_t now)
{
    int tone = find_tone();
    if (!st.beacon || now - live_ms < SETTLE_MS) {
        return;
    }
    if (tone != 0 && bc.run > 0 && abs(tone - bc.cand) <= 1) {
        bc.run++;
        bc.cand = tone; /* follows a slow drift */
    } else {
        bc.run = tone != 0;
        bc.cand = tone;
    }

    if (bc.run >= RUN) {
        bool jumped = bc.pitch != 0 && abs(bc.cand - bc.pitch) >= JUMP_BINS && bc.silent <= 3 * RUN;
        bool keyed = bc.pitch != 0 && bc.dropped;
        if (bc.pitch == 0 || bc.silent * HOP_MS > (float)WINDOW_MS) {
            bc.steady_from_ms = now;
        } else if (jumped || keyed) {
            change(now);
        }
        bc.pitch = bc.cand;
        bc.pitch_db = st.tone_db;
        bc.silent = 0;
        bc.dropped = false;
        if (now - bc.steady_from_ms >= STEADY_MS) {
            bc.whine = (unsigned)bc.cand;
            bc.whine_power = three(bc.whine);
            bc.whine_gone = 0;
        }
        if (now - bc.steady_from_ms >= STEADY_MS && (!bc.steady_said || now - bc.steady_said_ms >= STEADY_EVERY_MS)) {
            bc.steady_said = true;
            bc.steady_said_ms = now;
            deck_log(DECK_LOG_INFO, "MIC", "steady %d.%d kHz tone, not a beacon", tenth_khz(st.tone_hz) / 10, tenth_khz(st.tone_hz) % 10);
        }
    } else if (bc.pitch != 0) {
        bc.silent++;
        /* Switched off, rather than fading into the noise? */
        if (bc.silent <= 2 * RUN && db(three((unsigned)bc.pitch)) < bc.pitch_db - 12.0f) {
            bc.dropped = true;
        }
    }

    if (bc.changes == CHANGES && now - bc.change_ms[0] <= WINDOW_MS) {
        if (!bc.active) {
            bc.active = true;
            st.beacons++;
            deck_log(DECK_LOG_WARN, "MIC", "ultrasonic beacon, near %d.%d kHz",
                     tenth_khz((float)bc.pitch * FS / (float)N) / 10,
                     tenth_khz((float)bc.pitch * FS / (float)N) % 10);
            if (on_alert != NULL) {
                on_alert(DECK_LISTEN_BEACON);
            }
        }
        bc.last_ms = now;
    } else if (bc.active && now - bc.last_ms >= BEACON_GONE_MS) {
        bc.active = false;
        deck_log(DECK_LOG_INFO, "MIC", "beacon gone");
    }
}

/* -------------------------------------------------------- main loop */

static void forget(void) /* what was heard, and all that was learned from it */
{
    memset(hist, 0x55, sizeof hist); /* silence */
    memset(ring, 0, sizeof ring);
    memset(re, 0, sizeof re);
    memset(im, 0, sizeof im);
    memset(power, 0, sizeof power);
    hist_at = in_group = ring_at = fresh = fft_step = 0;
    stale = N / HOP + 1u;
}

static void apply(void)
{
    bool want = st.tripwire || st.beacon || metering;
    if (want && !st.live) {
        forget();
        st.slowest_us = st.load_pct = load_us = 0;
        load_ms = deck_port_millis();
        memset(&trip, 0, sizeof trip);
        memset(&bc, 0, sizeof bc);
        live_ms = deck_port_millis();
        st.live = mic->start();
        if (!st.live) {
            st.tripwire = st.beacon = metering = false;
            mic->stop();
            deck_log(DECK_LOG_ERROR, "MIC", "microphone failed to start");
            return;
        }
        deck_log(DECK_LOG_INFO, "MIC", "microphone on");
    } else if (!want && st.live) {
        mic->stop();
        st.live = false;
        forget();
        st.level_db = st.quiet_db = st.tone_hz = st.tone_db = 0;
        deck_log(DECK_LOG_INFO, "MIC", "microphone off");
    }
}

void deck_listen_off(void)
{
    st.tripwire = st.beacon = metering = false;
    apply();
}

/* True when a new spectrum's worth of samples is in. */
static bool feed(uint8_t b)
{
    hist[hist_at] = b;
    hist_at = (hist_at + 1u) % TAPS;
    if (++in_group < DECIM) {
        return false;
    }
    in_group = 0;
    float s = 0;
    unsigned k = 0;
    for (unsigned i = hist_at; i < TAPS; i++) { /* oldest first */
        s += lut[k++][hist[i]];
    }
    for (unsigned i = 0; i < hist_at; i++) {
        s += lut[k++][hist[i]];
    }
    ring[ring_at] = s;
    ring_at = (ring_at + 1u) % N;
    if (++fresh < HOP) {
        return false;
    }
    fresh = 0;
    if (stale > 0) {
        stale--;
        return false;
    }
    return true;
}

static void meter(uint32_t now)
{
    if (!metering) {
        return;
    }
    if ((int32_t)(now - meter_next) >= 0) {
        meter_next = now + 1000u;
        if (st.tone_hz > 0) {
            deck_printf(" tone %5d Hz at %d dB, room %d dB\r\n", whole(st.tone_hz), whole(st.tone_db),
                        whole(st.level_db));
        } else {
            deck_printf(" no tone from 17.5 to 21 kHz (%d dB), room %d dB\r\n", whole(st.tone_db),
                        whole(st.level_db));
        }
    }
    if ((int32_t)(now - meter_until) >= 0) {
        metering = false;
        deck_puts("listen: meter done\r\n");
        deck_shell_prompt();
        apply();
    }
}

/* One step of whatever is next; false if there is nothing to do. */
static bool work(void)
{
    static uint8_t buf[CHUNK];
    if (tables()) {
        return true;
    }
    if (fft_step != 0) {
        if (spectrum()) {
            uint32_t now = deck_port_millis();
            tripwire(now);
            beacon(now);
        }
        return true;
    }
    size_t want = sizeof buf, left = (HOP - fresh) * DECIM - in_group; /* never past a spectrum's end */
    size_t n = mic->read(buf, left < want ? left : want);
    if (n == DECK_LISTEN_GAP) {
        st.gaps++;
        forget();
        bc.run = 0;
        return true;
    }
    for (size_t k = 0; k < n; k++) {
        if (feed(buf[k])) {
            fft_step = 1;
        }
    }
    memset(buf, 0, n);
    return n > 0;
}

void deck_listen_tick(void)
{
    if (!st.live) {
        return;
    }
    uint32_t from = deck_port_micros(), us = 0;
    for (int i = 0; i < MAX_STEPS && us < BUDGET_US && work(); i++) {
        us = deck_port_micros() - from;
    }
    us = deck_port_micros() - from;
    if (us > st.slowest_us && us < 1000000u) { /* the board's counter wraps every 17 s */
        st.slowest_us = us;
    }
    uint32_t now = deck_port_millis();
    load_us += us < 1000000u ? us : 0;
    if (now - load_ms >= 1000u) {
        st.load_pct = load_us / (10u * (now - load_ms));
        load_us = 0;
        load_ms = now;
    }
    meter(now);
}

const deck_listen_status_t *deck_listen_status(void) { return &st; }

/* ------------------------------------------------------------- shell */

static void print_status(void)
{
    deck_printf("listen: microphone %s, tripwire %s, beacon %s\r\n", st.live ? "LIVE" : "off", st.tripwire ? "on" : "off",
                st.beacon ? "on" : "off");
    if (st.live) {
        deck_printf(" level %d dB, usual %d dB, trips at +%d dB (sens %u)\r\n", whole(st.level_db),
                    whole(st.quiet_db), whole(trip_margin()), sens);
        if (st.tone_hz > 0) {
            deck_printf(" high tone %d Hz at %d dB\r\n", whole(st.tone_hz), whole(st.tone_db));
        }
    }
    deck_printf(" trips %lu, K10 sounds ignored %lu, beacons %lu, gaps %lu, slowest step %lu us, load %lu%%\r\n", (unsigned long)st.trips,
                (unsigned long)st.muted, (unsigned long)st.beacons, (unsigned long)st.gaps,
                (unsigned long)st.slowest_us, (unsigned long)st.load_pct);
}

static void cmd_listen(int argc, char **argv)
{
    bool on = argc == 3 && strcmp(argv[2], "on") == 0, off = argc == 3 && strcmp(argv[2], "off") == 0;
    const char *a = argc > 1 ? argv[1] : "";
    /* Whoever plugs into an open link must not be able to turn a microphone on. */
    if (argc > 1 && !off && deck_link_in_remote_cmd() && !deck_link_status()->secured) {
        deck_puts("listen: not over an open link\r\n");
        return;
    }
    if (strcmp(a, "tripwire") == 0 && (on || off)) {
        st.tripwire = on;
        trip.pending = false;
        deck_log(DECK_LOG_INFO, "MIC", on ? "tripwire on" : "tripwire off");
        apply();
    } else if (strcmp(a, "beacon") == 0 && (on || off)) {
        st.beacon = on;
        memset(&bc, 0, sizeof bc);
        deck_log(DECK_LOG_INFO, "MIC", on ? "beacon detector on" : "beacon detector off");
        apply();
    } else if (strcmp(a, "sens") == 0 && argc == 3 && argv[2][0] >= '1' && argv[2][0] <= '9' && argv[2][1] == '\0') {
        sens = (unsigned)(argv[2][0] - '0');
    } else if (strcmp(a, "meter") == 0 && argc <= 3) {
        int s = argc == 3 ? atoi(argv[2]) : 15;
        s = s < 1 ? 1 : s > 120 ? 120 : s;
        metering = true;
        meter_next = deck_port_millis() + 1000u;
        meter_until = deck_port_millis() + (uint32_t)s * 1000u + 100u;
        apply();
        return;
    } else if (argc != 1) {
        deck_puts("usage: listen [tripwire on|off | beacon on|off | sens 1-9 | meter [s]]\r\n");
        return;
    }
    print_status();
}

static const deck_cmd_t cmds[] = {
    {"listen", "microphone: listen [tripwire|beacon on|off|sens|meter]", cmd_listen},
};

void deck_listen_init(const deck_listen_mic_t *m, void (*alert)(deck_listen_alert_t))
{
    mic = m;
    on_alert = alert;
    deck_shell_register(cmds, 1);
}

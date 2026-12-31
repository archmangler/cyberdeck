/*
 * DeckOS core API.
 *
 * DeckOS is the launcher-and-services layer of the cyberdeck. The core is
 * plain C99 with no hardware dependencies: every board supplies a small port
 * layer (deck_port.h) and the same core and apps run on the STM32H573I-DK,
 * the STM32N6570-DK and the host simulator.
 */
#ifndef DECK_H
#define DECK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DECK_VERSION "0.1.0"

/* ---------------------------------------------------------------- events */

typedef enum {
    DECK_EV_NONE = 0,
    DECK_EV_BUTTON,      /* short press of a user button, arg = button index */
    DECK_EV_BUTTON_LONG, /* long press; the core treats button 0 long as "home" */
    DECK_EV_KEY,         /* a key from a keyboard, arg = character */
    DECK_EV_TOUCH,       /* reserved: touch panel, arg = (x << 16) | y */
    DECK_EV_GESTURE,     /* reserved: camera hand gesture, arg = gesture id */
    DECK_EV_KEYWORD,     /* reserved: wake word or voice command, arg = id */
    DECK_EV_USER         /* first id free for app-defined events */
} deck_event_type_t;

typedef struct {
    uint16_t type; /* deck_event_type_t */
    uint16_t source;
    uint32_t arg;
    uint32_t time_ms;
} deck_event_t;

/* Event queue: single producer per context, safe to post from one interrupt
 * while the main loop drains it. Returns false if the queue was full. */
bool deck_event_post(uint16_t type, uint16_t source, uint32_t arg);
bool deck_event_pop(deck_event_t *out);
void deck_event_reset(void);
#define DECK_EVENT_QUEUE_LEN 32u /* power of two */

/* ------------------------------------------------------------------ apps */

typedef struct deck_app {
    const char *name;
    const char *summary;
    int (*init)(void);                     /* once at boot, may be NULL */
    void (*enter)(void);                   /* app comes to the front */
    void (*tick)(uint32_t now_ms);         /* every main-loop pass while in front */
    void (*event)(const deck_event_t *ev); /* input while in front */
    void (*exit)(void);                    /* app leaves the front; release resources */
} deck_app_t;

/* The app table, defined by the build (apps/apps.c), terminated by NULL. */
extern const deck_app_t *const deck_apps[];

void deck_apps_init(void);
size_t deck_app_count(void);
const deck_app_t *deck_app_at(size_t index);
const deck_app_t *deck_app_find(const char *name);
const deck_app_t *deck_app_current(void);
int deck_app_switch(const char *name); /* 0 on success, -1 if unknown */
void deck_app_home(void);              /* back to the first app (the launcher) */

/* --------------------------------------------------------------- intents */

/* Board-independent actions, e.g. from voice: "home", "open <app>",
 * "lights on", "lights off". Returns true on success; msg (may be NULL)
 * gets a short human-readable result. The deck link runs a peer's intents
 * with this. */
bool deck_intent_run(const char *intent, char *msg, size_t msg_len);
/* A board can add its own: return false if the intent is not one of them. */
void deck_intent_set_extra(bool (*fn)(const char *intent, char *msg, size_t msg_len));
void deck_intent_init(void); /* registers the "do" shell command */

/* ------------------------------------------------------------------ time */

/* Wall time. A board with its own source (internet, host OS) sets it as
 * authoritative; others take it from the deck link. tz is minutes east of UTC. */
void deck_time_set(uint32_t unix_s, int16_t tz_offset_min, bool authoritative);
/* From the board's own internet source, which knows no time zone: authoritative,
 * and keeps the zone already set or the first one the link peer tells us. */
void deck_time_set_utc(uint32_t unix_s);
bool deck_time_get(uint32_t *unix_s, int16_t *tz_offset_min); /* false if unknown */
bool deck_time_authoritative(void);
bool deck_time_format(char *buf, size_t len); /* "2026-12-26 11:49:00 UTC+7" */
void deck_time_init(void);                     /* registers the "date" command */

/* --------------------------------------------------------------- console */

/* While set, console output is also passed to fn (the deck link uses this to
 * return a remote command's output). */
void deck_console_set_tee(void (*fn)(const char *s, size_t len));
void deck_printf(const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;
void deck_puts(const char *s);

/* -------------------------------------------------------- operations log */

typedef enum { DECK_LOG_INFO, DECK_LOG_WARN, DECK_LOG_ERROR } deck_log_sev_t;

#ifndef DECK_LOG_LEN
#define DECK_LOG_LEN 256u /* entries kept in RAM, about 56 bytes each */
#endif
#define DECK_LOG_COLS 40 /* widest line deck_log_wrap() makes */

typedef struct {
    uint32_t time_ms;
    uint8_t sev;   /* deck_log_sev_t */
    char tag[5];   /* SYS, APP, BTN, LED, CMD, LINK, TIME, DO */
    char text[46];
} deck_log_entry_t;

/* Main loop only. Never log secrets: the log is shown on screen. */
void deck_log(deck_log_sev_t sev, const char *tag, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;
uint32_t deck_log_total(void); /* entries ever logged; changes when there is news */
uint32_t deck_log_first(void); /* oldest entry still kept */
const deck_log_entry_t *deck_log_get(uint32_t seq); /* NULL if gone */
void deck_log_clear(void);
void deck_log_time(uint32_t at_ms, char out[9]); /* "hh:mm:ss" */
unsigned deck_log_wrap(const deck_log_entry_t *e, unsigned cols, char lines[][DECK_LOG_COLS + 1], unsigned max);
void deck_log_init(void); /* registers the "log" command */
void deck_log_tick(uint32_t now_ms);

/* ----------------------------------------------------------------- shell */

typedef struct {
    const char *name;
    const char *help;
    void (*run)(int argc, char **argv);
} deck_cmd_t;

#define DECK_SHELL_MAX_ARGS 8
#define DECK_SHELL_LINE_LEN 96

void deck_shell_init(void);
/* Boards and apps can add commands (up to DECK_SHELL_MAX_EXTRA tables).
 * The table must stay valid for the life of the program. */
#define DECK_SHELL_MAX_EXTRA 20
int deck_shell_register(const deck_cmd_t *cmds, size_t count);
void deck_shell_feed(int c);          /* one character of console input */
void deck_shell_exec(char *line);     /* run one command line (modified in place) */
int deck_shell_split(char *line, char **argv, int max); /* returns argc */
void deck_shell_prompt(void);

/* ------------------------------------------------------------- telemetry */

typedef struct {
    uint32_t loops;          /* main-loop passes since boot */
    uint32_t loops_per_sec;  /* measured over the last full second */
    uint32_t events_posted;
    uint32_t events_dropped;
    uint32_t app_switches;
    uint32_t max_tick_us;    /* slowest foreground tick, if the port can time it */
} deck_stats_t;

extern volatile deck_stats_t deck_stats;
void deck_telemetry_tick(uint32_t now_ms);

/* ------------------------------------------------------------- main loop */

void deck_init(void); /* after the port is up */
void deck_step(void); /* one pass: input, events, foreground tick, telemetry */

#endif /* DECK_H */

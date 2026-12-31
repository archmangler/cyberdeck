/* Two detectors on one digital microphone: a sound tripwire and a detector for
 * near-ultrasonic tracking beacons. They measure loudness and tones; sound is
 * never stored, printed or sent. */
#ifndef DECK_LISTEN_H
#define DECK_LISTEN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DECK_LISTEN_PDM_HZ 3072000u /* bits per second from the microphone */
#define DECK_LISTEN_GAP ((size_t)-1)

typedef struct {
    bool (*start)(void); /* also turns the "microphone live" indicators on */
    void (*stop)(void);  /* and off */
    /* Raw bits, eight per byte, oldest first in bit 0. Returns the bytes copied,
     * 0 if none are waiting, DECK_LISTEN_GAP if some were lost. */
    size_t (*read)(uint8_t *pdm, size_t max);
} deck_listen_mic_t;

typedef struct {
    bool live;          /* the microphone is running */
    bool tripwire, beacon;
    float level_db;     /* loudness now, dB below full scale */
    float quiet_db;     /* how loud the room's louder moments usually are */
    float tone_hz, tone_db; /* strongest tone from 17.5 to 21 kHz, 0 if none stands out */
    uint32_t trips, beacons, muted; /* counts since reset */
    uint32_t gaps;
    uint32_t load_pct;   /* of the processor, over the last second */
    uint32_t slowest_us; /* longest deck_listen_tick() since the microphone started */
} deck_listen_status_t;

typedef enum { DECK_LISTEN_SOUND, DECK_LISTEN_BEACON } deck_listen_alert_t;

/* Registers the `listen` command. Nothing starts by itself. */
void deck_listen_init(const deck_listen_mic_t *mic, void (*alert)(deck_listen_alert_t what));
void deck_listen_off(void); /* everything, the microphone too */
void deck_listen_tick(void); /* every main-loop pass */
/* The K10 is making a noise: the tripwire ignores the next second or so. */
void deck_listen_hush(void);
const deck_listen_status_t *deck_listen_status(void);

#endif /* DECK_LISTEN_H */

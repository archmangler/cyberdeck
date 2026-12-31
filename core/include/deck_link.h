/*
 * Deck link: how DeckOS boards talk to each other.
 *
 * One board-to-board link over any byte stream (UART, TCP, USB serial).
 * It carries:
 *   - hello      who is on the other end (board, DeckOS version)
 *   - events     DeckOS events, e.g. the K10's voice commands, so one board's
 *                input can drive another board's apps
 *   - commands   run a shell command on the peer and get its output back
 *   - telemetry  the peer's uptime, loop rate and front app, every 5 s
 *   - ping       keepalive and round-trip time
 *
 * Wire format: each frame is COBS-encoded and ends with a 0x00 byte, so a
 * receiver can always resynchronise at the next zero. Decoded frame:
 *
 *   [ver=1][type][seq][payload 0..DECK_LINK_MAX_PAYLOAD][crc16 lo][crc16 hi]
 *
 * crc16 is CRC-16/CCITT-FALSE over ver..payload. Multi-byte fields in
 * payloads are little-endian. Frames with a bad CRC or version are counted
 * and dropped.
 *
 * Ports attach a transport (a write function) and feed received bytes to
 * deck_link_rx(). The core does the rest from deck_step().
 *
 * Security. Without a key the link is open: anything that can reach the
 * transport can run shell commands. With the same 32-byte key on both boards
 * ("link key") it is secured, and a board with a key ignores every open frame:
 *
 *   [ver=2][type][seq][counter u32][payload, encrypted][tag 16][crc16]
 *
 * Hellos carry two random nonces, the sender's and an echo of the receiver's,
 * and an HMAC-SHA-256 tag (not encrypted). A board is up once it has seen its
 * own latest nonce echoed, which a recording cannot do. Each direction then
 * gets its own session key, HMAC(key, label | sender nonce | receiver nonce),
 * for ChaCha20-Poly1305 with the counter as nonce. A counter that does not
 * grow is a replay. Every nonce starts one session at most.
 *
 * Limits: whoever learns the key can read recorded traffic too, and nothing
 * stops someone who can reach the wire from jamming it.
 */
#ifndef DECK_LINK_H
#define DECK_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "deck.h"

#define DECK_LINK_VERSION 1u
#define DECK_LINK_MAX_PAYLOAD 200u
#define DECK_LINK_VERSION_SECURE 2u
#define DECK_LINK_MAX_FRAME (3u + 4u + DECK_LINK_MAX_PAYLOAD + 16u + 2u)
#define DECK_LINK_MAX_WIRE (DECK_LINK_MAX_FRAME + DECK_LINK_MAX_FRAME / 254u + 2u)

#define DECK_LINK_HELLO_MS 1000u     /* hello every second until the peer answers */
#define DECK_LINK_PING_MS 2000u      /* keepalive while up */
#define DECK_LINK_TIMEOUT_MS 6000u   /* no frames for this long: link down */
#define DECK_LINK_TELEM_MS 5000u
#define DECK_LINK_TIME_MS 60000u  /* a board with real time shares it this often */

/* Events that arrive from the peer are posted locally with this bit set in
 * their source, so apps can tell local and remote input apart. */
#define DECK_SRC_REMOTE 0x8000u

/* Event sources used across boards (low bits of deck_event_t.source). */
#define DECK_SRC_VOICE 1u /* DECK_EV_KEYWORD: arg 0 = wake word, n = command n */
#define DECK_SRC_SOUND 2u /* DECK_EV_KEYWORD: loud sound */
#define DECK_SRC_MOTION 3u /* DECK_EV_USER: the board was moved */
#define DECK_SRC_SENTRY 4u /* DECK_EV_USER: the sentry camera took photo number arg */
#define DECK_SRC_VISION 5u /* DECK_EV_USER: the vision model found arg objects */

typedef enum {
    DECK_LINK_HELLO = 1, /* u8 reply flag, (secured: nonce 16, echo 16,) "board\0version\0" */
    DECK_LINK_PING = 2,  /* u32 sender time */
    DECK_LINK_PONG = 3,  /* the ping's u32, echoed */
    DECK_LINK_EVENT = 4, /* u16 type, u16 source, u32 arg */
    DECK_LINK_CMD = 5,   /* shell command line (text, no terminator) */
    DECK_LINK_OUT = 6,   /* console output of a CMD (text chunk) */
    DECK_LINK_DONE = 7,  /* end of a CMD's output */
    DECK_LINK_TELEM = 8, /* "key=value key=value" text */
    DECK_LINK_INTENT = 9,     /* u8 id, intent text: run with deck_intent_run() */
    DECK_LINK_INTENT_ACK = 10, /* u8 id, u8 ok, result text */
    DECK_LINK_TIME = 11        /* u32 unix seconds, i16 tz minutes: from a board with real time */
} deck_link_type_t;

/* Which local events go to the peer (deck_link_set_forward). */
#define DECK_LINK_FWD_KEYWORD (1u << DECK_EV_KEYWORD)
#define DECK_LINK_FWD_BUTTON ((1u << DECK_EV_BUTTON) | (1u << DECK_EV_BUTTON_LONG))
#define DECK_LINK_FWD_ALL 0xFFFFu

typedef void (*deck_link_write_fn)(const uint8_t *data, size_t len, void *ctx);

typedef struct {
    bool attached, up;
    bool secured;      /* a key is set and in use */
    uint32_t rejected; /* frames that arrived whole but failed the security checks */
    uint32_t last_reject_ms;
    const char *transport;
    char peer_board[32];
    char peer_version[12];
    char peer_telem[DECK_LINK_MAX_PAYLOAD + 1];
    uint32_t rx_frames, tx_frames, rx_errors, rtt_ms;
    uint32_t up_since_ms, last_rx_ms, telem_ms, last_error_ms; /* when, by deck_port_millis() */
} deck_link_status_t;

/* Transport. Attaching replaces any previous transport. */
void deck_link_attach(deck_link_write_fn write, void *ctx, const char *transport_name);
void deck_link_detach(void);
void deck_link_rx(const uint8_t *data, size_t len); /* feed received bytes */

/* Called by the core: timers from deck_step(), forwarding from event dispatch. */
void deck_link_tick(uint32_t now_ms);
void deck_link_on_event(const deck_event_t *ev);
void deck_link_init(void); /* loads the key, registers the "link" shell command */

/* For a transport that ends inside this board (a self-test): run it open even
 * if a key is set. Call before attaching. */
void deck_link_set_self_test(bool on);

/* A port can add its own "link" subcommands (transport settings). The
 * handler gets the full argv and returns true if it handled them; it is also
 * called with argc == 1 after the status lines, to print its settings. */
void deck_link_set_port_cmd(bool (*handler)(int argc, char **argv));

/* A port can append its own "key=value" pairs (sensors, battery) to the
 * telemetry it sends every 5 s. Write into buf, return the length. */
void deck_link_set_telem_extra(size_t (*fn)(char *buf, size_t len));

/* For apps and ports. */
bool deck_link_send(uint8_t type, const void *payload, size_t len);
bool deck_link_send_event(uint16_t type, uint16_t source, uint32_t arg);
bool deck_link_run(const char *cmdline); /* run a shell command on the peer */

/* Ask the peer to run an intent. The answer arrives through the handler
 * (ok, the peer's result text). Returns false if the link is down. */
bool deck_link_send_intent(const char *intent);
void deck_link_set_intent_ack_handler(void (*handler)(bool ok, const char *msg));
/* Intents for which fn returns true are done with: not logged, printed or
 * answered. For notices sent several times a second. */
void deck_link_set_quiet_intent(bool (*fn)(const char *intent));
void deck_link_set_forward(uint32_t mask);
bool deck_link_in_remote_cmd(void); /* true while running a peer's command (e.g. refuse passwd) */
uint32_t deck_link_forward(void);
const deck_link_status_t *deck_link_status(void);

/* Framing helpers, exposed for tests. Return the output length, 0 on error. */
size_t deck_link_cobs_encode(const uint8_t *in, size_t len, uint8_t *out, size_t out_max);
size_t deck_link_cobs_decode(const uint8_t *in, size_t len, uint8_t *out, size_t out_max);
uint16_t deck_link_crc16(const uint8_t *data, size_t len);

#endif

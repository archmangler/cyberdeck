/* Deck link: board-to-board messages. See deck_link.h for the protocol. */
#include <stdio.h>
#include <string.h>

#include "deck.h"
#include "deck_link.h"
#include "deck_port.h"

static deck_link_write_fn tx_fn;
static void *tx_ctx;
static deck_link_status_t st;
static uint8_t tx_seq;
static uint32_t fwd_mask = DECK_LINK_FWD_KEYWORD;
static uint32_t last_hello_ms, last_ping_ms, last_telem_ms;
static uint32_t ping_sent_ms, last_time_ms;
static bool time_due;
static bool hello_pending; /* we owe the peer a hello reply */
static bool in_remote_cmd; /* executing a peer's CMD: console output is mirrored back */
static bool waiting_output; /* we sent a CMD and are printing its output */
static bool got_output;     /* ...and some has arrived */

static bool (*port_cmd)(int argc, char **argv);
static void (*intent_ack)(bool ok, const char *msg);
static size_t (*telem_extra)(char *buf, size_t len);
static uint8_t intent_id;

static uint8_t rx_buf[DECK_LINK_MAX_WIRE];
static size_t rx_len;
static bool rx_overflow;

/* ------------------------------------------------------------ framing */

uint16_t deck_link_crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

size_t deck_link_cobs_encode(const uint8_t *in, size_t len, uint8_t *out, size_t out_max)
{
    size_t o = 1, code_at = 0;
    uint8_t code = 1;
    if (out_max < len + len / 254u + 1u) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        if (in[i] == 0) {
            out[code_at] = code;
            code_at = o++;
            code = 1;
        } else {
            out[o++] = in[i];
            if (++code == 0xFF) {
                out[code_at] = code;
                code_at = o++;
                code = 1;
            }
        }
    }
    out[code_at] = code;
    return o;
}

size_t deck_link_cobs_decode(const uint8_t *in, size_t len, uint8_t *out, size_t out_max)
{
    size_t i = 0, o = 0;
    while (i < len) {
        uint8_t code = in[i++];
        if (code == 0) {
            return 0;
        }
        for (uint8_t k = 1; k < code; k++) {
            if (i >= len || o >= out_max || in[i] == 0) {
                return 0;
            }
            out[o++] = in[i++];
        }
        if (code != 0xFF && i < len) {
            if (o >= out_max) {
                return 0;
            }
            out[o++] = 0;
        }
    }
    return o;
}

bool deck_link_send(uint8_t type, const void *payload, size_t len)
{
    if (tx_fn == NULL || len > DECK_LINK_MAX_PAYLOAD) {
        return false;
    }
    uint8_t frame[DECK_LINK_MAX_FRAME];
    uint8_t wire[DECK_LINK_MAX_WIRE];
    frame[0] = DECK_LINK_VERSION;
    frame[1] = type;
    frame[2] = tx_seq++;
    if (len > 0) {
        memcpy(frame + 3, payload, len);
    }
    uint16_t crc = deck_link_crc16(frame, 3 + len);
    frame[3 + len] = (uint8_t)crc;
    frame[4 + len] = (uint8_t)(crc >> 8);
    size_t n = deck_link_cobs_encode(frame, 5 + len, wire, sizeof wire - 1);
    if (n == 0) {
        return false;
    }
    wire[n++] = 0;
    tx_fn(wire, n, tx_ctx);
    st.tx_frames++;
    return true;
}

/* --------------------------------------------------------- messages */

static size_t text_len(const char *s, size_t max)
{
    size_t n = 0;
    while (n < max && s[n] != '\0') {
        n++;
    }
    return n;
}

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, (uint16_t)v);
    put16(p + 2, (uint16_t)(v >> 16));
}

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t get32(const uint8_t *p) { return get16(p) | ((uint32_t)get16(p + 2) << 16); }

static void send_hello(bool reply)
{
    uint8_t p[1 + 32 + 12];
    const char *board = deck_port_board_name();
    size_t bl = strlen(board), vl = strlen(DECK_VERSION);
    bl = bl > 31 ? 31 : bl;
    vl = vl > 11 ? 11 : vl;
    p[0] = reply ? 1 : 0;
    memcpy(p + 1, board, bl);
    p[1 + bl] = 0;
    memcpy(p + 2 + bl, DECK_VERSION, vl);
    p[2 + bl + vl] = 0;
    deck_link_send(DECK_LINK_HELLO, p, 3 + bl + vl);
}

bool deck_link_send_event(uint16_t type, uint16_t source, uint32_t arg)
{
    uint8_t p[8];
    put16(p, type);
    put16(p + 2, source);
    put32(p + 4, arg);
    return deck_link_send(DECK_LINK_EVENT, p, sizeof p);
}

static void send_telem(void)
{
    char t[DECK_LINK_MAX_PAYLOAD];
    const deck_app_t *app = deck_app_current();
    int n = snprintf(t, sizeof t, "up=%lu loops=%lu app=%s",
                     (unsigned long)(deck_port_millis() / 1000u), (unsigned long)deck_stats.loops_per_sec,
                     app != NULL ? app->name : "-");
    if (n <= 0) {
        return;
    }
    size_t len = (size_t)n < sizeof t ? (size_t)n : sizeof t - 1;
    if (telem_extra != NULL && len + 2 < sizeof t) {
        t[len] = ' ';
        size_t extra = telem_extra(t + len + 1, sizeof t - len - 1);
        if (extra > 0) {
            len += 1 + (extra < sizeof t - len - 1 ? extra : sizeof t - len - 2);
        }
    }
    deck_link_send(DECK_LINK_TELEM, t, len);
}

/* Console output while running a peer's command goes back as OUT frames. */
static void tee_out(const char *s, size_t len)
{
    while (len > 0) {
        size_t n = len > DECK_LINK_MAX_PAYLOAD ? DECK_LINK_MAX_PAYLOAD : len;
        deck_link_send(DECK_LINK_OUT, s, n);
        s += n;
        len -= n;
    }
}

static void run_remote(const uint8_t *p, size_t len)
{
    char line[DECK_SHELL_LINE_LEN];
    if (len >= sizeof line) {
        len = sizeof line - 1;
    }
    memcpy(line, p, len);
    line[len] = '\0';
    deck_printf("\r\nlink: peer runs '%s'\r\n", line);
    in_remote_cmd = true;
    deck_log(DECK_LOG_INFO, "LINK", "peer runs a command");
    deck_console_set_tee(tee_out);
    deck_shell_exec(line);
    deck_console_set_tee(NULL);
    in_remote_cmd = false;
    deck_link_send(DECK_LINK_DONE, NULL, 0);
    deck_shell_prompt();
}

static const char *event_name(uint16_t type)
{
    switch (type) {
    case DECK_EV_BUTTON: return "button";
    case DECK_EV_BUTTON_LONG: return "button-long";
    case DECK_EV_KEY: return "key";
    case DECK_EV_TOUCH: return "touch";
    case DECK_EV_GESTURE: return "gesture";
    case DECK_EV_KEYWORD: return "keyword";
    default: return "user";
    }
}

static void handle_frame(const uint8_t *f, size_t len, uint32_t now)
{
    if (len < 5 || f[0] != DECK_LINK_VERSION ||
        deck_link_crc16(f, len - 2) != (uint16_t)(f[len - 2] | (f[len - 1] << 8))) {
        st.rx_errors++;
        st.last_error_ms = now;
        return;
    }
    const uint8_t type = f[1];
    const uint8_t *p = f + 3;
    const size_t n = len - 5;
    st.rx_frames++;
    st.last_rx_ms = now;

    if (type == DECK_LINK_HELLO && n >= 3) {
        size_t bl = text_len((const char *)p + 1, n - 1);
        size_t take = bl < sizeof st.peer_board - 1 ? bl : sizeof st.peer_board - 1;
        memcpy(st.peer_board, p + 1, take);
        st.peer_board[take] = '\0';
        st.peer_version[0] = '\0';
        if (2 + bl < n) {
            size_t vl = text_len((const char *)p + 2 + bl, n - 2 - bl);
            vl = vl < sizeof st.peer_version - 1 ? vl : sizeof st.peer_version - 1;
            memcpy(st.peer_version, p + 2 + bl, vl);
            st.peer_version[vl] = '\0';
        }
        if (p[0] == 0) {
            hello_pending = true; /* answer from tick, not from inside rx */
        }
        if (!st.up) {
            st.up = true;
            st.up_since_ms = now;
            time_due = true; /* share our clock with the new peer */
            deck_printf("\r\nlink: up, peer %s (DeckOS %s) over %s\r\n", st.peer_board, st.peer_version,
                        st.transport);
            deck_log(DECK_LOG_INFO, "LINK", "up: %s", st.peer_board);
            deck_shell_prompt();
        }
        return;
    }
    if (!st.up) {
        hello_pending = true; /* traffic from a peer that missed our hello */
    }
    switch (type) {
    case DECK_LINK_PING:
        if (n >= 4) {
            deck_link_send(DECK_LINK_PONG, p, 4);
        }
        break;
    case DECK_LINK_PONG:
        if (n >= 4 && get32(p) == ping_sent_ms) {
            st.rtt_ms = now - ping_sent_ms;
        }
        break;
    case DECK_LINK_EVENT:
        if (n >= 8) {
            uint16_t et = get16(p), src = get16(p + 2);
            uint32_t arg = get32(p + 4);
            deck_printf("\r\nlink: %s event from %s, source %u, arg %lu\r\n", event_name(et),
                        st.peer_board[0] ? st.peer_board : "peer", (unsigned)src, (unsigned long)arg);
            deck_event_post(et, (uint16_t)(src | DECK_SRC_REMOTE), arg);
            deck_shell_prompt();
        }
        break;
    case DECK_LINK_CMD:
        if (in_remote_cmd) {
            break; /* no nesting */
        }
        run_remote(p, n);
        break;
    case DECK_LINK_OUT:
        if (waiting_output) {
            if (!got_output) {
                got_output = true;
                deck_puts("\r\n"); /* the local prompt is already on this line */
            }
            deck_port_write((const char *)p, n);
        }
        break;
    case DECK_LINK_DONE:
        if (waiting_output) {
            waiting_output = false;
            if (got_output) {
                deck_shell_prompt();
            }
        }
        break;
    case DECK_LINK_INTENT:
        if (n >= 2) {
            char intent[64], msg[80];
            size_t take = n - 1 < sizeof intent - 1 ? n - 1 : sizeof intent - 1;
            memcpy(intent, p + 1, take);
            intent[take] = '\0';
            deck_log(DECK_LOG_INFO, "LINK", "peer asks: %s", intent);
            bool ok = deck_intent_run(intent, msg, sizeof msg);
            deck_printf("\r\nlink: %s asks '%s': %s\r\n", st.peer_board[0] ? st.peer_board : "peer", intent, msg);
            uint8_t ack[2 + 80];
            size_t ml = strlen(msg);
            ack[0] = p[0];
            ack[1] = ok ? 1 : 0;
            memcpy(ack + 2, msg, ml);
            deck_link_send(DECK_LINK_INTENT_ACK, ack, 2 + ml);
            deck_shell_prompt();
        }
        break;
    case DECK_LINK_INTENT_ACK:
        if (n >= 2) {
            char msg[80];
            size_t take = n - 2 < sizeof msg - 1 ? n - 2 : sizeof msg - 1;
            memcpy(msg, p + 2, take);
            msg[take] = '\0';
            if (intent_ack != NULL) {
                intent_ack(p[1] != 0, msg);
            } else {
                deck_printf("\r\nlink: peer %s: %s\r\n", p[1] ? "ok" : "failed", msg);
                deck_shell_prompt();
            }
        }
        break;
    case DECK_LINK_TIME:
        if (n >= 6) {
            bool had = deck_time_get(NULL, NULL);
            deck_time_set(get32(p), (int16_t)get16(p + 4), false);
            if (!had && deck_time_get(NULL, NULL)) {
                char t[40];
                deck_time_format(t, sizeof t);
                deck_log(DECK_LOG_INFO, "TIME", "set from %s", st.peer_board);
                deck_printf("\r\nlink: time from %s: %s\r\n", st.peer_board, t);
                deck_shell_prompt();
            }
        }
        break;
    case DECK_LINK_TELEM: {
        size_t take = n < sizeof st.peer_telem - 1 ? n : sizeof st.peer_telem - 1;
        memcpy(st.peer_telem, p, take);
        st.peer_telem[take] = '\0';
        st.telem_ms = now;
        break;
    }
    default:
        break; /* unknown types are ignored, so newer peers can add some */
    }
}

/* -------------------------------------------------------- public API */

void deck_link_attach(deck_link_write_fn write, void *ctx, const char *transport_name)
{
    tx_fn = write;
    tx_ctx = ctx;
    rx_len = 0;
    rx_overflow = false;
    st.attached = write != NULL;
    st.up = false;
    st.transport = transport_name != NULL ? transport_name : "?";
    st.peer_board[0] = st.peer_version[0] = st.peer_telem[0] = '\0';
    last_hello_ms = deck_port_millis() - DECK_LINK_HELLO_MS; /* hello on the next tick */
    waiting_output = false;
}

void deck_link_detach(void)
{
    if (st.up) {
        deck_puts("\r\nlink: down\r\n");
        deck_log(DECK_LOG_WARN, "LINK", "down");
    }
    tx_fn = NULL;
    st.attached = st.up = false;
    waiting_output = false;
}

void deck_link_rx(const uint8_t *data, size_t len)
{
    uint32_t now = deck_port_millis();
    for (size_t i = 0; i < len; i++) {
        if (data[i] != 0) {
            if (rx_len < sizeof rx_buf) {
                rx_buf[rx_len++] = data[i];
            } else {
                rx_overflow = true;
            }
            continue;
        }
        if (rx_len > 0) {
            uint8_t frame[DECK_LINK_MAX_FRAME];
            size_t n = rx_overflow ? 0 : deck_link_cobs_decode(rx_buf, rx_len, frame, sizeof frame);
            if (n == 0) {
                st.rx_errors++;
                st.last_error_ms = now;
            } else {
                handle_frame(frame, n, now);
            }
        }
        rx_len = 0;
        rx_overflow = false;
    }
}

void deck_link_tick(uint32_t now)
{
    if (tx_fn == NULL) {
        return;
    }
    if (hello_pending) {
        hello_pending = false;
        send_hello(true);
    }
    if (!st.up) {
        if (now - last_hello_ms >= DECK_LINK_HELLO_MS) {
            last_hello_ms = now;
            send_hello(false);
        }
        return;
    }
    if (now - st.last_rx_ms >= DECK_LINK_TIMEOUT_MS) {
        st.up = false;
        waiting_output = false;
        deck_printf("\r\nlink: lost %s\r\n", st.peer_board);
        deck_log(DECK_LOG_WARN, "LINK", "lost %s", st.peer_board);
        deck_shell_prompt();
        return;
    }
    if (now - last_ping_ms >= DECK_LINK_PING_MS) {
        last_ping_ms = now;
        ping_sent_ms = now;
        uint8_t p[4];
        put32(p, now);
        deck_link_send(DECK_LINK_PING, p, 4);
    }
    if (deck_time_authoritative() && (time_due || now - last_time_ms >= DECK_LINK_TIME_MS)) {
        uint32_t unix_s;
        int16_t tz;
        deck_time_get(&unix_s, &tz);
        uint8_t p[6];
        put32(p, unix_s);
        put16(p + 4, (uint16_t)tz);
        deck_link_send(DECK_LINK_TIME, p, sizeof p);
        time_due = false;
        last_time_ms = now;
    }
    if (now - last_telem_ms >= DECK_LINK_TELEM_MS) {
        last_telem_ms = now;
        send_telem();
    }
}

void deck_link_on_event(const deck_event_t *ev)
{
    if (!st.up || (ev->source & DECK_SRC_REMOTE) != 0 || ev->type >= 32u ||
        (fwd_mask & (1u << ev->type)) == 0) {
        return;
    }
    deck_link_send_event(ev->type, ev->source, ev->arg);
}

bool deck_link_run(const char *cmdline)
{
    if (!st.up || in_remote_cmd) {
        return false;
    }
    size_t n = strlen(cmdline);
    if (n > DECK_LINK_MAX_PAYLOAD) {
        return false;
    }
    got_output = false;
    waiting_output = deck_link_send(DECK_LINK_CMD, cmdline, n);
    return waiting_output;
}

bool deck_link_in_remote_cmd(void) { return in_remote_cmd; }

bool deck_link_send_intent(const char *intent)
{
    uint8_t p[1 + 63];
    size_t n = strlen(intent);
    if (!st.up || n == 0 || n > sizeof p - 1) {
        return false;
    }
    p[0] = ++intent_id;
    memcpy(p + 1, intent, n);
    return deck_link_send(DECK_LINK_INTENT, p, 1 + n);
}

void deck_link_set_intent_ack_handler(void (*handler)(bool ok, const char *msg)) { intent_ack = handler; }

void deck_link_set_port_cmd(bool (*handler)(int argc, char **argv)) { port_cmd = handler; }
void deck_link_set_telem_extra(size_t (*fn)(char *buf, size_t len)) { telem_extra = fn; }
void deck_link_set_forward(uint32_t mask) { fwd_mask = mask; }
uint32_t deck_link_forward(void) { return fwd_mask; }
const deck_link_status_t *deck_link_status(void) { return &st; }

/* -------------------------------------------------------------- shell */

static void print_status(void)
{
    if (!st.attached) {
        deck_puts("link: no transport\r\n");
        if (port_cmd != NULL) {
            char *none[1] = {"link"};
            port_cmd(1, none);
        }
        return;
    }
    if (!st.up) {
        deck_printf("link: %s, waiting for a peer\r\n", st.transport);
    } else {
        deck_printf("link: up over %s\r\n peer %s\r\n DeckOS %s, rtt %lu ms\r\n", st.transport, st.peer_board,
                    st.peer_version, (unsigned long)st.rtt_ms);
        if (st.peer_telem[0] != '\0') {
            deck_printf(" %s\r\n", st.peer_telem);
        }
    }
    deck_printf(" frames rx %lu tx %lu, errors %lu\r\n fwd: %s\r\n", (unsigned long)st.rx_frames,
                (unsigned long)st.tx_frames, (unsigned long)st.rx_errors,
                fwd_mask == 0 ? "off" : (fwd_mask == DECK_LINK_FWD_ALL ? "all" : "keyword"));
    if (port_cmd != NULL) {
        char *none[1] = {"link"};
        port_cmd(1, none);
    }
}

static void cmd_link(int argc, char **argv)
{
    if (argc == 1) {
        print_status();
    } else if (strcmp(argv[1], "run") == 0 && argc >= 3) {
        /* rejoin the words; quote any that hold spaces */
        char line[DECK_LINK_MAX_PAYLOAD + 1];
        size_t o = 0;
        for (int i = 2; i < argc && o < sizeof line - 1; i++) {
            bool q = strchr(argv[i], ' ') != NULL;
            o += (size_t)snprintf(line + o, sizeof line - o, q ? "%s\"%s\"" : "%s%s", i > 2 ? " " : "", argv[i]);
        }
        if (o >= sizeof line) {
            o = sizeof line - 1;
        }
        line[o] = '\0';
        if (!deck_link_run(line)) {
            deck_puts(in_remote_cmd ? "link: can't relay from a remote command\r\n" : "link: not connected\r\n");
        }
    } else if (strcmp(argv[1], "do") == 0 && argc >= 3) {
        char intent[64];
        size_t o = 0;
        for (int i = 2; i < argc && o < sizeof intent - 1; i++) {
            o += (size_t)snprintf(intent + o, sizeof intent - o, i > 2 ? " %s" : "%s", argv[i]);
        }
        if (!deck_link_send_intent(intent)) {
            deck_puts("link: not connected\r\n");
        }
    } else if (strcmp(argv[1], "fwd") == 0 && argc == 3) {
        if (strcmp(argv[2], "all") == 0) {
            fwd_mask = DECK_LINK_FWD_ALL;
        } else if (strcmp(argv[2], "keyword") == 0) {
            fwd_mask = DECK_LINK_FWD_KEYWORD;
        } else if (strcmp(argv[2], "off") == 0) {
            fwd_mask = 0;
        } else {
            deck_puts("usage: link fwd keyword|all|off\r\n");
            return;
        }
        print_status();
    } else if (strcmp(argv[1], "send") == 0 && argc == 5) {
        /* link send <type> <source> <arg>: inject an event on the peer */
        unsigned long t = 0, s = 0, a = 0;
        sscanf(argv[2], "%lu", &t);
        sscanf(argv[3], "%lu", &s);
        sscanf(argv[4], "%lu", &a);
        if (!st.up || !deck_link_send_event((uint16_t)t, (uint16_t)s, (uint32_t)a)) {
            deck_puts("link: not connected\r\n");
        }
    } else if (port_cmd == NULL || !port_cmd(argc, argv)) {
        deck_puts("usage: link [run <cmd> | do <intent> | fwd keyword|all|off | send <type> <src> <arg>]\r\n");
    }
}

static const deck_cmd_t link_cmds[] = {
    {"link", "board link: link [run <cmd> | fwd ..]", cmd_link},
};

void deck_link_init(void) { deck_shell_register(link_cmds, 1); }

/* voice: offline voice control with Espressif's ESP-SR.
 *
 * Say "Computer" (WakeNet9), then a command (MultiNet7, English), all on the
 * K10 with no network. Each result reaches DeckOS as a DECK_EV_KEYWORD event
 * (source 1: arg 0 = wake word, arg n = command n), and the built-in
 * commands below also act on their own: open apps, go home, lights.
 *
 * Audio path: k10_audio (16 kHz stereo) -> sink -> AFE feed (audio task)
 *             AFE fetch -> WakeNet / MultiNet (voice task, core 1)
 *             results -> FreeRTOS queue -> k10_voice_poll() (main loop)
 * The DeckOS event queue has one producer (the main loop), so results cross
 * over through the FreeRTOS queue.
 *
 * App:   A: listen now (skip the wake word)   B: voice on/off   hold A: home
 * Shell: voice [on|off|commands|listen|target local|remote|try <phrase>]
 *
 * The K10 is the deck's only listener for words: other boards understand
 * none, so one "Computer" never wakes two of them. "Security node ..."
 * commands go to the linked H573I-DK whatever the mode. */
#include <string.h>

#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_heap_caps.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "model_path.h"
#include "nvs.h"

#include "deck.h"
#include "deck_link.h"
#include "deck_panel.h"
#include "deck_port.h"
#include "deck_power.h"
#include "k10_board.h"

#define LISTEN_MS 6000 /* how long to wait for a command after the wake word */

/* The commands. Phrases are plain English; MultiNet7 works out the sounds.
 * Several phrases can share an id. `intent` is a portable action (see
 * deck_intent_run) that runs on this K10 or, in remote mode, on the board
 * at the other end of the deck link. Commands without one act on the K10
 * itself, whatever the mode. */
typedef struct {
    int id;
    const char *phrase;
    const char *intent;
} voice_cmd_t;

enum {
    CMD_HOME = 1, CMD_CAMERA, CMD_METER, CMD_NETWORK, CMD_SYSINFO, CMD_LIGHTLAB, CMD_LIGHTS_ON, CMD_LIGHTS_OFF,
    CMD_HELP, CMD_LINK_OPEN, CMD_LINK_CLOSE, CMD_REBOOT, CMD_POWER, CMD_POWER_ALL, CMD_REMOTE, CMD_LOCAL, CMD_CONFIRM,
    CMD_TEMP, CMD_HUMIDITY, CMD_LIGHT, CMD_SENSORS,
    CMD_SENTRY_ON, CMD_SENTRY_OFF, CMD_PHOTO, CMD_VISION, CMD_REPORT,
    CMD_NODE_LIGHTS_ON, CMD_NODE_LIGHTS_OFF, CMD_NODE_HOME, CMD_NODE_SYSINFO, CMD_NODE_REPORT
};

static const voice_cmd_t cmds[] = {
    {CMD_HOME, "go home", "home"},
    {CMD_HOME, "go back", "home"},
    {CMD_CAMERA, "open camera", "open camera"},
    {CMD_CAMERA, "show camera", "open camera"},
    {CMD_METER, "open sound meter", "open listen"},
    {CMD_NETWORK, "open network", "open wifi"},
    {CMD_NETWORK, "network status", "open wifi"},
    {CMD_SYSINFO, "system info", "open sysinfo"},
    {CMD_SYSINFO, "system status", "open sysinfo"},
    {CMD_LIGHTLAB, "open light lab", "open ledlab"},
    {CMD_LIGHTS_ON, "lights on", "lights on"},
    {CMD_LIGHTS_ON, "turn on the lights", "lights on"},
    {CMD_LIGHTS_OFF, "lights off", "lights off"},
    {CMD_LIGHTS_OFF, "turn off the lights", "lights off"},
    /* always the K10's own */
    {CMD_LINK_OPEN, "connect", NULL},
    {CMD_LINK_CLOSE, "disconnect", NULL},
    {CMD_REBOOT, "reboot", NULL}, /* asks for "confirm" next */
    {CMD_POWER, "power down", NULL}, /* this K10; the H573I-DK stays on guard */
    {CMD_POWER_ALL, "power down everything", NULL},
    {CMD_POWER_ALL, "full power down", NULL},
    {CMD_CONFIRM, "confirm", NULL},
    /* not just "remote": it sounds too much like "reboot" */
    {CMD_REMOTE, "remote control", NULL},
    {CMD_LOCAL, "local control", NULL},
    {CMD_TEMP, "temperature", NULL},
    {CMD_HUMIDITY, "humidity", NULL},
    {CMD_LIGHT, "light level", NULL},
    {CMD_SENSORS, "sensors", NULL},
    {CMD_SENSORS, "environment", NULL},
    {CMD_SENTRY_ON, "start sentry", NULL},
    {CMD_SENTRY_OFF, "stop sentry", NULL},
    {CMD_PHOTO, "take a photo", NULL},
    {CMD_PHOTO, "take a picture", NULL},
    {CMD_VISION, "what do you see", NULL},
    {CMD_VISION, "open vision", NULL},
    {CMD_REPORT, "report", NULL},
    {CMD_REPORT, "status report", NULL},
    /* the H573I-DK, over the deck link */
    {CMD_NODE_LIGHTS_ON, "security node lights on", NULL},
    {CMD_NODE_LIGHTS_OFF, "security node lights off", NULL},
    {CMD_NODE_HOME, "security node go home", NULL},
    {CMD_NODE_SYSINFO, "security node system info", NULL},
    {CMD_NODE_REPORT, "security node report", NULL},
    {CMD_NODE_REPORT, "security node status", NULL},
    {CMD_HELP, "show commands", NULL},
    {CMD_HELP, "what can you do", NULL},
};
#define NCMDS (sizeof cmds / sizeof cmds[0])

typedef enum { MSG_WAKE, MSG_COMMAND, MSG_TIMEOUT } msg_kind_t;
typedef struct {
    msg_kind_t kind;
    int id;
    int phrase;
    float prob;
} voice_msg_t;

static esp_afe_sr_iface_t *afe;
static esp_afe_sr_data_t *afe_data;
static esp_mn_iface_t *mn;
static model_iface_data_t *mn_data;
static QueueHandle_t results;
static int16_t *feed_buf;
static int feed_chunk, feed_fill;
static volatile bool enabled, force_listen, listening;
static bool ready;
static char status[48] = "not started";
static char last_heard[40] = "-";
static uint32_t wakes, heard;
static bool remote_mode;          /* send intents to the link peer */
static int armed; /* CMD_REBOOT, CMD_POWER or CMD_POWER_ALL waiting for "confirm"; 0: none */
static uint32_t armed_until;
#define CONFIRM_MS 8000u
static bool ack_pending;
static uint32_t ack_deadline_ms;
#define ACK_TIMEOUT_MS 1500u

/* ------------------------------------------------- audio side (tasks) */

static void feed_sink(const int16_t *stereo, size_t frames)
{
    if (!enabled) {
        return;
    }
    while (frames > 0) {
        size_t n = (size_t)(feed_chunk - feed_fill);
        if (n > frames) {
            n = frames;
        }
        if (k10_audio_speaking()) { /* do not listen to ourselves */
            memset(feed_buf + feed_fill * 2, 0, n * 2 * sizeof(int16_t));
        } else {
            memcpy(feed_buf + feed_fill * 2, stereo, n * 2 * sizeof(int16_t));
        }
        feed_fill += (int)n;
        stereo += n * 2;
        frames -= n;
        if (feed_fill == feed_chunk) {
            afe->feed(afe_data, feed_buf);
            feed_fill = 0;
        }
    }
}

static void voice_task(void *arg)
{
    (void)arg;
    uint32_t mn_chunks = 0;
    for (;;) {
        afe_fetch_result_t *res = afe->fetch(afe_data);
        if (res == NULL || res->ret_value == ESP_FAIL) {
            continue;
        }
        if (!listening) {
            if (res->wakeup_state == WAKENET_DETECTED || force_listen) {
                force_listen = false;
                listening = true;
                mn_chunks = 0;
                mn->clean(mn_data);
                afe->disable_wakenet(afe_data);
                voice_msg_t m = {.kind = MSG_WAKE};
                xQueueSend(results, &m, 0);
            }
            continue;
        }
        mn_chunks++;
        esp_mn_state_t st = mn->detect(mn_data, res->data);
        if (st == ESP_MN_STATE_DETECTING) {
            continue;
        }
        voice_msg_t m = {.kind = MSG_TIMEOUT};
        if (st == ESP_MN_STATE_DETECTED) {
            esp_mn_results_t *r = mn->get_results(mn_data);
            if (r != NULL && r->num > 0) {
                m.kind = MSG_COMMAND;
                m.id = r->command_id[0];
                m.phrase = r->phrase_id[0];
                m.prob = r->prob[0];
            }
        }
        xQueueSend(results, &m, 0);
        listening = false;
        afe->enable_wakenet(afe_data);
    }
}

/* ------------------------------------------------------------- setup */

static bool load_flag(const char *key, bool dflt)
{
    nvs_handle_t h;
    uint8_t v = dflt;
    if (nvs_open("deck", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, key, &v);
        nvs_close(h);
    }
    return v != 0;
}

static void save_flag(const char *key, bool on)
{
    nvs_handle_t h;
    if (nvs_open("deck", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, key, on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

static bool voice_start(void)
{
    if (ready) {
        return true;
    }
    srmodel_list_t *models = esp_srmodel_init("model");
    if (models == NULL || models->num == 0) {
        snprintf(status, sizeof status, "no speech models in flash");
        return false;
    }
    char *mn_name = esp_srmodel_filter(models, ESP_MN_PREFIX, ESP_MN_ENGLISH);
    if (esp_srmodel_filter(models, ESP_WN_PREFIX, NULL) == NULL || mn_name == NULL) {
        snprintf(status, sizeof status, "speech models missing");
        return false;
    }

    /* "MN": channel 0 is the microphone, channel 1 is not used. */
    afe_config_t *cfg = afe_config_init("MN", models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
    cfg->afe_perferred_core = 1;
    cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
    afe = esp_afe_handle_from_config(cfg);
    afe_data = afe->create_from_config(cfg);
    afe_config_free(cfg);
    if (afe_data == NULL) {
        snprintf(status, sizeof status, "audio front end failed");
        return false;
    }

    mn = esp_mn_handle_from_name(mn_name);
    mn_data = mn->create(mn_name, LISTEN_MS);
    if (mn_data == NULL) {
        snprintf(status, sizeof status, "command model failed");
        return false;
    }
    esp_mn_commands_alloc(mn, mn_data);
    esp_mn_commands_clear();
    for (size_t i = 0; i < NCMDS; i++) {
        esp_mn_commands_add(cmds[i].id, cmds[i].phrase);
    }
    esp_mn_error_t *err = esp_mn_commands_update();
    int failed = 0;
    if (err != NULL) {
        for (int i = 0; i < err->num; i++) {
            deck_printf("voice: could not add \"%s\"\r\n", err->phrases[i]->string);
        }
        failed = err->num;
    }
    deck_printf("voice: %d phrases loaded\r\n", (int)NCMDS - failed);

    if (afe->get_fetch_chunksize(afe_data) != mn->get_samp_chunksize(mn_data)) {
        snprintf(status, sizeof status, "chunk size mismatch");
        return false;
    }
    feed_chunk = afe->get_feed_chunksize(afe_data);
    feed_buf = heap_caps_malloc((size_t)feed_chunk * 2 * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    results = xQueueCreate(8, sizeof(voice_msg_t));
    if (feed_buf == NULL || results == NULL || !k10_audio_start()) {
        snprintf(status, sizeof status, "out of memory or no mic");
        return false;
    }
    xTaskCreatePinnedToCore(voice_task, "deck_voice", 8192, NULL, 5, NULL, 1);
    k10_audio_set_sink(feed_sink);
    ready = true;
    snprintf(status, sizeof status, "ready");
    return true;
}

/* ------------------------------------------------- main loop side */

static void run_heard(const voice_cmd_t *c, const char *how);

/* As if the phrase had been heard: tests everything but the recogniser. */
static void try_phrase(int argc, char **argv)
{
    char want[48] = "";
    for (int i = 0; i < argc; i++) {
        size_t n = strlen(want);
        snprintf(want + n, sizeof want - n, "%s%s", i > 0 ? " " : "", argv[i]);
    }
    for (size_t i = 0; i < NCMDS; i++) {
        if (strcmp(cmds[i].phrase, want) == 0) {
            run_heard(&cmds[i], "typed");
            return;
        }
    }
    deck_puts("voice: not one of the phrases (voice commands)\r\n");
}

static const voice_cmd_t *find_cmd(int id)
{
    for (size_t i = 0; i < NCMDS; i++) {
        if (cmds[i].id == id) {
            return &cmds[i];
        }
    }
    return NULL;
}

static void set_remote(bool on)
{
    remote_mode = on;
    save_flag("voice_tgt", on);
    deck_printf("voice: controls %s\r\n", on ? "the linked board" : "this K10");
}

/* The peer's answer to an intent we sent. */
static void on_ack(bool ok, const char *msg)
{
    if (deck_power_ack(ok, msg) || !ack_pending) {
        return;
    }
    ack_pending = false;
    k10_audio_tone(ok ? K10_TONE_OK : K10_TONE_FAIL);
    deck_printf("voice: %s: %s\r\n", ok ? "peer did it" : "peer failed", msg);
}

static bool send_to_peer(const char *intent)
{
    if (!deck_link_send_intent(intent)) {
        return false;
    }
    ack_pending = true; /* on_ack plays the tone */
    ack_deadline_ms = deck_port_millis() + ACK_TIMEOUT_MS;
    deck_printf("voice: '%s' -> %s\r\n", intent, deck_link_status()->peer_board);
    return true;
}

static void run_node(int id)
{
    static const struct {
        int id;
        const char *intent;
    } map[] = {{CMD_NODE_LIGHTS_ON, "lights on"},
               {CMD_NODE_LIGHTS_OFF, "lights off"},
               {CMD_NODE_HOME, "home"},
               {CMD_NODE_SYSINFO, "open sysinfo"}};
    if (id == CMD_NODE_REPORT) {
        k10_node_report(); /* says so itself if the node is not there */
        return;
    }
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++) {
        if (map[i].id == id && k10_node_linked() && send_to_peer(map[i].intent)) {
            return;
        }
    }
    deck_puts("voice: the security node is not linked\r\n");
    k10_audio_tone(K10_TONE_FAIL);
}

static void run_intent(const voice_cmd_t *c)
{
    if (remote_mode && send_to_peer(c->intent)) {
        return;
    }
    if (remote_mode) {
        deck_puts("voice: no linked board, doing it here\r\n");
    }
    char msg[64];
    bool ok = deck_intent_run(c->intent, msg, sizeof msg);
    k10_audio_tone(ok ? K10_TONE_OK : K10_TONE_FAIL);
    if (!ok) {
        deck_printf("voice: %s\r\n", msg);
    }
    deck_event_post(DECK_EV_KEYWORD, DECK_SRC_VOICE, (uint32_t)c->id); /* for the app in front */
}

static void cancel_armed(void)
{
    if (armed != 0) {
        armed = 0;
        deck_puts("voice: cancelled\r\n");
    }
}

static void run_local(const voice_cmd_t *c)
{
    switch (c->id) {
    case CMD_LINK_OPEN:
    case CMD_LINK_CLOSE:
        if (k10_screen_claimed()) {
            deck_app_home(); /* so the address shows on the screen */
        }
        k10_link_set_tcp(c->id == CMD_LINK_OPEN);
        break;
    case CMD_REBOOT:
    case CMD_POWER:
    case CMD_POWER_ALL:
        armed = c->id;
        armed_until = deck_port_millis() + CONFIRM_MS;
        deck_printf("voice: %s? say \"confirm\"\r\n",
                    c->id == CMD_REBOOT  ? "reboot"
                    : c->id == CMD_POWER ? "power down this K10 only"
                                         : "power down both boards");
        if (k10_sentry_kept() > 0) {
            deck_printf("voice: %lu photos in memory will be lost\r\n", (unsigned long)k10_sentry_kept());
        }
        k10_audio_tone(K10_TONE_WAKE);
        if (c->id == CMD_POWER_ALL) {
            k10_audio_tone(K10_TONE_WAKE); /* two beeps: two boards */
        }
        force_listen = true; /* no need to say "Computer" again */
        return;
    case CMD_CONFIRM:
        if (armed == 0 || (int32_t)(deck_port_millis() - armed_until) > 0) {
            armed = 0;
            deck_puts("voice: nothing to confirm\r\n");
            k10_audio_tone(K10_TONE_FAIL);
            return;
        }
        if (armed != CMD_REBOOT) {
            bool all = armed == CMD_POWER_ALL;
            armed = 0;
            deck_power_down(all); /* beeps when it knows */
            return;
        }
        deck_puts("voice: rebooting...\r\n");
        k10_audio_tone(K10_TONE_OK);
        vTaskDelay(pdMS_TO_TICKS(250)); /* let the tone play */
        deck_port_reboot();
        break;
    case CMD_REMOTE:
    case CMD_LOCAL:
        set_remote(c->id == CMD_REMOTE);
        break;
    case CMD_HELP:
        deck_app_switch("voice");
        break;
    case CMD_SENTRY_ON:
    case CMD_SENTRY_OFF:
        k10_sentry_set(c->id == CMD_SENTRY_ON);
        deck_app_switch("sentry");
        break;
    case CMD_REPORT:
        k10_report();
        return; /* the report speaks for itself, no OK tone */
    case CMD_NODE_LIGHTS_ON:
    case CMD_NODE_LIGHTS_OFF:
    case CMD_NODE_HOME:
    case CMD_NODE_SYSINFO:
    case CMD_NODE_REPORT:
        run_node(c->id);
        return; /* the tone waits for the node's answer */
    case CMD_VISION:
        deck_app_switch("vision");
        break;
    case CMD_PHOTO:
        k10_sentry_snap();
        deck_puts("voice: taking a photo\r\n");
        break;
    case CMD_TEMP:
    case CMD_HUMIDITY:
    case CMD_LIGHT:
    case CMD_SENSORS: {
        k10_env_t e;
        k10_env_get(&e);
        deck_app_switch("env"); /* the big readout */
        if (c->id == CMD_TEMP && e.th_ok) {
            deck_printf("voice: %.1f C\r\n", e.temp_c);
        } else if (c->id == CMD_HUMIDITY && e.th_ok) {
            deck_printf("voice: %.0f %% humidity\r\n", e.rh);
        } else if (c->id == CMD_LIGHT && e.light_ok) {
            deck_printf("voice: %.0f lux\r\n", e.lux);
        } else if (c->id != CMD_SENSORS) {
            deck_puts("voice: no reading\r\n");
            k10_audio_tone(K10_TONE_FAIL);
            return;
        }
        break;
    }
    default:
        return;
    }
    k10_audio_tone(K10_TONE_OK);
}

/* The H573I-DK's detectors have no speaker or camera of their own. */
static bool node_alert(const char *intent, char *msg, size_t len)
{
    bool sound = strcmp(intent, "alert sound") == 0;
    if (!sound && strcmp(intent, "alert beacon") != 0) {
        return false;
    }
    k10_say_warning();
    if (sound && k10_cam_ready()) {
        k10_sentry_snap();
    }
    snprintf(msg, len, "%s", sound ? "alarm: loud sound" : "alarm: ultrasonic beacon");
    return true;
}

/* While we make a noise, tell the H573I-DK's sound tripwire that it is us. */
static void announce_noise(void)
{
    static uint32_t said_ms;
    static bool was;
    bool is = k10_audio_speaking();
    uint32_t now = deck_port_millis();
    if (is && (!was || now - said_ms >= 400u) && k10_node_linked()) {
        char v[4];
        const char *telem = deck_link_status()->peer_telem; /* empty in a link's first seconds */
        if (telem[0] == '\0' || deck_telem_get(telem, "mic", v, sizeof v)) { /* knows the word */
            deck_link_send_intent("hush");
        }
        said_ms = now;
    }
    was = is;
}

void k10_voice_poll(void)
{
    announce_noise();
    if (ack_pending && (int32_t)(deck_port_millis() - ack_deadline_ms) >= 0) {
        ack_pending = false;
        k10_audio_tone(K10_TONE_FAIL);
        deck_puts("voice: no answer from the linked board\r\n");
    }
    voice_msg_t m;
    if (!ready || xQueueReceive(results, &m, 0) != pdTRUE) {
        return;
    }
    if (m.kind == MSG_WAKE) {
        wakes++;
        k10_audio_tone(K10_TONE_WAKE);
        deck_port_led_set(2, true); /* magenta: listening */
        deck_puts("voice: listening...\r\n");
        deck_event_post(DECK_EV_KEYWORD, DECK_SRC_VOICE, 0);
        return;
    }
    deck_port_led_set(2, false);
    if (m.kind == MSG_TIMEOUT) {
        cancel_armed();
        k10_audio_tone(K10_TONE_FAIL);
        deck_puts("voice: didn't catch that\r\n");
        return;
    }
    const voice_cmd_t *c = find_cmd(m.id);
    if (c == NULL) {
        return;
    }
    char how[8];
    snprintf(how, sizeof how, "%d%%", (int)(m.prob * 100));
    run_heard(c, how);
}

static void run_heard(const voice_cmd_t *c, const char *how)
{
    heard++;
    if (c->id != CMD_CONFIRM) {
        cancel_armed();
    }
    snprintf(last_heard, sizeof last_heard, "%s", c->phrase);
    deck_printf("voice: \"%s\" (%s)\r\n", c->phrase, how);
    if (c->intent != NULL) {
        run_intent(c);
    } else {
        run_local(c);
    }
}

/* ------------------------------------------------------- app + shell */

static void print_commands(void)
{
    int last = 0;
    for (size_t i = 0; i < NCMDS; i++) {
        if (cmds[i].id != last) {
            deck_printf(" \"%s\"\r\n", cmds[i].phrase);
            last = cmds[i].id;
        }
    }
}

static void print_all_phrases(void)
{
    for (size_t i = 0; i < NCMDS; i++) {
        deck_printf(" %2d %s\r\n", cmds[i].id, cmds[i].phrase);
    }
}

static void print_status(void)
{
    deck_printf("voice: %s, %s\r\n controls: %s\r\n", enabled ? "on" : "off", status,
                remote_mode ? "linked board (remote)" : "this K10 (local)");
    deck_printf(" wakes %lu, heard %lu\r\n last: %s\r\n", (unsigned long)wakes, (unsigned long)heard, last_heard);
}

static void set_enabled(bool on)
{
    if (on && !voice_start()) {
        deck_printf("voice: %s\r\n", status);
        return;
    }
    enabled = on;
    save_flag("voice", on);
}

static void cmd_voice(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "on") == 0) {
        set_enabled(true);
    } else if (argc == 2 && strcmp(argv[1], "off") == 0) {
        set_enabled(false);
    } else if (argc == 2 && strcmp(argv[1], "commands") == 0) {
        deck_puts("say \"Computer\", then any of:\r\n");
        print_all_phrases();
        return;
    } else if (argc == 3 && strcmp(argv[1], "target") == 0) {
        set_remote(strcmp(argv[2], "remote") == 0 || strcmp(argv[2], "peer") == 0);
    } else if (argc == 2 && strcmp(argv[1], "listen") == 0) {
        force_listen = enabled;
    } else if (argc >= 3 && strcmp(argv[1], "try") == 0) {
        try_phrase(argc - 2, argv + 2);
        return;
    } else if (argc != 1) {
        deck_puts("usage: voice [on|off|commands|listen|target local|remote|try <phrase>]\r\n");
        return;
    }
    print_status();
}

static const deck_cmd_t voice_cmds[] = {
    {"voice", "voice control: voice [on|off|commands|listen|target ..|try ..]", cmd_voice},
};

static int init(void)
{
    enabled = load_flag("voice", true);
    remote_mode = load_flag("voice_tgt", false);
    deck_link_set_intent_ack_handler(on_ack);
    deck_intent_set_extra(node_alert);
    if (enabled && !voice_start()) {
        enabled = false;
        deck_printf("voice: %s\r\n", status);
    }
    k10_speech_init();
    return deck_shell_register(voice_cmds, 1);
}

static void enter(void)
{
    deck_puts("\r\n-- voice --\r\nsay \"Computer\", then:\r\n");
    print_commands();
    deck_puts(" A: listen now  B: on/off\r\n");
    print_status();
}

static void event(const deck_event_t *ev)
{
    if (ev->type == DECK_EV_BUTTON && ev->source == 0) {
        if (enabled) {
            force_listen = true;
        } else {
            deck_puts("voice is off (B turns it on)\r\n");
        }
    } else if (ev->type == DECK_EV_BUTTON && ev->source == 1) {
        set_enabled(!enabled);
        print_status();
    }
}

const deck_app_t voice_app = {
    .name = "voice",
    .summary = "say \"Computer\"",
    .init = init,
    .enter = enter,
    .event = event,
};

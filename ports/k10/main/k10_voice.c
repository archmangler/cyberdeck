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
 * Shell: voice [on|off|commands|listen]  */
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
#include "deck_port.h"
#include "k10_board.h"

#define LISTEN_MS 6000 /* how long to wait for a command after the wake word */

/* The commands. Phrases are plain English; MultiNet7 works out the sounds.
 * Several phrases can share an id. `app` opens that app; NULL acts below. */
typedef struct {
    int id;
    const char *phrase;
    const char *app;
} voice_cmd_t;

enum { CMD_HOME = 1, CMD_CAMERA, CMD_METER, CMD_NETWORK, CMD_SYSINFO, CMD_LIGHTLAB, CMD_LIGHTS_ON, CMD_LIGHTS_OFF, CMD_HELP, CMD_LINK_OPEN, CMD_LINK_CLOSE };

static const voice_cmd_t cmds[] = {
    {CMD_HOME, "go home", "launcher"},
    {CMD_HOME, "go back", "launcher"},
    {CMD_CAMERA, "open camera", "camera"},
    {CMD_CAMERA, "show camera", "camera"},
    {CMD_METER, "open sound meter", "listen"},
    {CMD_NETWORK, "open network", "wifi"},
    {CMD_NETWORK, "network status", "wifi"},
    {CMD_SYSINFO, "system info", "sysinfo"},
    {CMD_SYSINFO, "system status", "sysinfo"},
    {CMD_LIGHTLAB, "open light lab", "ledlab"},
    {CMD_LIGHTS_ON, "lights on", NULL},
    {CMD_LIGHTS_ON, "turn on the lights", NULL},
    {CMD_LIGHTS_OFF, "lights off", NULL},
    {CMD_LIGHTS_OFF, "turn off the lights", NULL},
    /* longer phrases than the rest: "open link" alone is close to "open light lab" */
    {CMD_LINK_OPEN, "open link", NULL},
    {CMD_LINK_OPEN, "open the link", NULL},
    {CMD_LINK_OPEN, "start the link", NULL},
    {CMD_LINK_OPEN, "enable the link", NULL},
    {CMD_LINK_OPEN, "connect to the mac", NULL},
    {CMD_LINK_CLOSE, "terminate link", NULL},
    {CMD_LINK_CLOSE, "terminate the link", NULL},
    {CMD_LINK_CLOSE, "close the link", NULL},
    {CMD_LINK_CLOSE, "stop the link", NULL},
    {CMD_HELP, "show commands", "voice"},
    {CMD_HELP, "what can you do", "voice"},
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
        memcpy(feed_buf + feed_fill * 2, stereo, n * 2 * sizeof(int16_t));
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

static bool load_enabled(void)
{
    nvs_handle_t h;
    uint8_t v = 1; /* on unless turned off */
    if (nvs_open("deck", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "voice", &v);
        nvs_close(h);
    }
    return v != 0;
}

static void save_enabled(bool on)
{
    nvs_handle_t h;
    if (nvs_open("deck", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "voice", on ? 1 : 0);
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

static void lights(bool on)
{
    for (unsigned i = 0; i < deck_port_led_count(); i++) {
        deck_port_led_set(i, on);
    }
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

void k10_voice_poll(void)
{
    voice_msg_t m;
    if (!ready || xQueueReceive(results, &m, 0) != pdTRUE) {
        return;
    }
    if (m.kind == MSG_WAKE) {
        wakes++;
        deck_port_led_set(2, true); /* magenta: listening */
        deck_puts("voice: listening...\r\n");
        deck_event_post(DECK_EV_KEYWORD, 1, 0);
        return;
    }
    deck_port_led_set(2, false);
    if (m.kind == MSG_TIMEOUT) {
        deck_puts("voice: didn't catch that\r\n");
        return;
    }
    const voice_cmd_t *c = find_cmd(m.id);
    if (c == NULL) {
        return;
    }
    heard++;
    snprintf(last_heard, sizeof last_heard, "%s", c->phrase);
    deck_printf("voice: \"%s\" (%d%%)\r\n", c->phrase, (int)(m.prob * 100));
    if (c->app != NULL) {
        if (strcmp(c->app, "launcher") == 0) {
            deck_app_home();
        } else if (deck_app_current() != deck_app_find(c->app)) {
            deck_app_switch(c->app);
        }
    } else if (m.id == CMD_LIGHTS_ON || m.id == CMD_LIGHTS_OFF) {
        lights(m.id == CMD_LIGHTS_ON);
    } else if (m.id == CMD_LINK_OPEN || m.id == CMD_LINK_CLOSE) {
        if (k10_screen_claimed()) {
            deck_app_home(); /* so the address shows on the screen */
        }
        k10_link_set_tcp(m.id == CMD_LINK_OPEN);
    }
    deck_event_post(DECK_EV_KEYWORD, 1, (uint16_t)m.id); /* for the app in front */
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
    deck_printf("voice: %s, %s\r\n", enabled ? "on" : "off", status);
    deck_printf(" wakes %lu, heard %lu\r\n last: %s\r\n", (unsigned long)wakes, (unsigned long)heard, last_heard);
}

static void set_enabled(bool on)
{
    if (on && !voice_start()) {
        deck_printf("voice: %s\r\n", status);
        return;
    }
    enabled = on;
    save_enabled(on);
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
    } else if (argc == 2 && strcmp(argv[1], "listen") == 0) {
        force_listen = enabled;
    } else if (argc != 1) {
        deck_puts("usage: voice [on|off|commands|listen]\r\n");
        return;
    }
    print_status();
}

static const deck_cmd_t voice_cmds[] = {
    {"voice", "voice control: voice [on|off|commands|listen]", cmd_voice},
};

static int init(void)
{
    enabled = load_enabled();
    if (enabled && !voice_start()) {
        enabled = false;
        deck_printf("voice: %s\r\n", status);
    }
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

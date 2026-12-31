/* Spoken status report: "Computer, report".
 *
 * The K10 strings together recorded words and phrases (voice/clips.h,
 * built by tools/make_voice.py) into sentences about itself, the network,
 * the deck link, the camera, the sensors, memory, storage and power. The
 * same report is printed on the console as text.
 *
 * Shell:
 *   report                 speak and print the report
 *   report node            the same for the linked H573I-DK ("security node report")
 *   say <words or numbers> speak words from the vocabulary, e.g. say status report 42
 *   say volume <0-10>      speech volume (saved)
 *   say stop               stop speaking */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "driver/temperature_sensor.h"
#include "esp_heap_caps.h"
#include "esp_wifi.h"
#include "nvs.h"

#include "deck.h"
#include "deck_link.h"
#include "deck_panel.h"
#include "deck_port.h"
#include "k10_board.h"
#include "voice/clips.h"

static temperature_sensor_handle_t tsens;
static char text[640]; /* the printed version of what is being said */
static size_t text_len;

/* --------------------------------------------------------- speaking */

static void add_text(const char *s)
{
    int n = snprintf(text + text_len, sizeof text - text_len, "%s%s",
                     text_len && text[text_len - 1] != '\n' ? " " : "", s);
    if (n > 0) {
        text_len += (size_t)n < sizeof text - text_len ? (size_t)n : sizeof text - text_len - 1;
    }
}

static void say(k10_say_t id)
{
    k10_say(id);
    add_text(k10_clips[id].text);
}

static void say_quiet_number(int n)  /* the audio side of say_int */
{
    static const k10_say_t ones[20] = {
        K10_SAY_N0, K10_SAY_N1, K10_SAY_N2, K10_SAY_N3, K10_SAY_N4, K10_SAY_N5, K10_SAY_N6,
        K10_SAY_N7, K10_SAY_N8, K10_SAY_N9, K10_SAY_N10, K10_SAY_N11, K10_SAY_N12, K10_SAY_N13,
        K10_SAY_N14, K10_SAY_N15, K10_SAY_N16, K10_SAY_N17, K10_SAY_N18, K10_SAY_N19};
    static const k10_say_t tens[10] = {0, 0, K10_SAY_N20, K10_SAY_N30, K10_SAY_N40,
                                       K10_SAY_N50, K10_SAY_N60, K10_SAY_N70, K10_SAY_N80, K10_SAY_N90};
    if (n < 0) {
        k10_say(K10_SAY_MINUS);
        n = -n;
    }
    if (n >= 1000000) {
        n = 999999;
    }
    if (n >= 1000) {
        say_quiet_number(n / 1000);
        k10_say(K10_SAY_THOUSAND);
        n %= 1000;
        if (n == 0) {
            return;
        }
    }
    if (n >= 100) {
        k10_say(ones[n / 100]);
        k10_say(K10_SAY_HUNDRED);
        n %= 100;
        if (n == 0) {
            return;
        }
    }
    if (n < 20) {
        k10_say(ones[n]);
    } else {
        k10_say(tens[n / 10]);
        if (n % 10) {
            k10_say(ones[n % 10]);
        }
    }
}

static void say_int(int n)
{
    char b[16];
    snprintf(b, sizeof b, "%d", n);
    add_text(b);
    say_quiet_number(n);
}

static void say_dec1(float v) /* one decimal: "24 point 5" */
{
    int t = (int)(v * 10.0f + (v < 0 ? -0.5f : 0.5f));
    char b[16];
    snprintf(b, sizeof b, "%s%d.%d", t < 0 ? "-" : "", abs(t) / 10, abs(t) % 10);
    add_text(b);
    if (t < 0) {
        k10_say(K10_SAY_MINUS);
    }
    say_quiet_number(abs(t) / 10);
    if (abs(t) % 10) {
        k10_say(K10_SAY_POINT);
        say_quiet_number(abs(t) % 10);
    }
}

static void pause(unsigned ms)
{
    k10_say_pause(ms);
}

static void end_sentence(void)
{
    if (text_len > 0 && text[text_len - 1] != '\n' && text_len < sizeof text - 2) {
        text[text_len++] = '\n';
        text[text_len] = '\0';
    }
    pause(250);
}

/* --------------------------------------------------------- the report */

static int chip_temp(float *c)
{
    return tsens != NULL && temperature_sensor_get_celsius(tsens, c) == ESP_OK;
}

static void begin(void)
{
    text_len = 0;
    text[0] = '\0';
    k10_audio_start();
    k10_say_stop();
}

static void say_uptime(uint32_t up)
{
    say(K10_SAY_UPTIME);
    if (up >= 86400u) {
        say_int((int)(up / 86400u));
        say(up / 86400u == 1 ? K10_SAY_DAY : K10_SAY_DAYS);
    }
    if (up >= 3600u) {
        say_int((int)(up / 3600u % 24u));
        say(up / 3600u % 24u == 1 ? K10_SAY_HOUR : K10_SAY_HOURS);
    }
    say_int((int)(up / 60u % 60u));
    say(up / 60u % 60u == 1 ? K10_SAY_MINUTE : K10_SAY_MINUTES);
    end_sentence();
}

void k10_say_warning(void)
{
    k10_audio_start();
    k10_audio_tone(K10_TONE_FAIL);
    k10_say(K10_SAY_WARNING);
}

static void print_text(void)
{
    deck_puts("\r\n");
    for (char *line = text, *nl; *line; line = nl + 1) { /* console wants \r\n */
        nl = strchr(line, '\n');
        if (nl == NULL) {
            deck_printf("%s\r\n", line);
            break;
        }
        *nl = '\0';
        deck_printf("  %s\r\n", line);
    }
}

bool k10_node_linked(void)
{
    const deck_link_status_t *ls = deck_link_status();
    return ls->up && strstr(ls->peer_board, "H573") != NULL;
}

/* A number the node reports about itself, or 0. */
static uint32_t node_value(const char *key)
{
    char v[12];
    return deck_telem_get(deck_link_status()->peer_telem, key, v, sizeof v) ? (uint32_t)strtoul(v, NULL, 10) : 0;
}

/* "Security node report". There are no recorded clips for link security, so
 * those findings are a spoken "Warning." and words on the console. */
void k10_node_report(void)
{
    const deck_link_status_t *ls = deck_link_status();
    begin();
    say(K10_SAY_STATUS_REPORT);
    say(K10_SAY_BOARD_H573);
    end_sentence();
    if (!k10_node_linked()) {
        say(K10_SAY_WARNING);
        say(K10_SAY_LINK_WARN);
        end_sentence();
        print_text();
        return;
    }
    if (ls->peer_telem[0] != '\0') { /* none in the first seconds of a link */
        say_uptime(node_value("up") + (deck_port_millis() - ls->telem_ms) / 1000u);
    }
    say(K10_SAY_LINK_UP);
    say(K10_SAY_ROUND_TRIP);
    say_int((int)ls->rtt_ms);
    say(K10_SAY_MILLISECONDS);
    end_sentence();

    uint32_t refused = node_value("refused"), dropped = node_value("drop");
    int warns = !ls->secured + (refused > 0) + (dropped > 0);
    if (warns == 0) {
        say(K10_SAY_ALL_NOMINAL);
    } else {
        char b[48];
        say(warns == 1 ? K10_SAY_WARNING : K10_SAY_WARNINGS);
        if (!ls->secured) {
            add_text("The link has no key.");
        }
        if (refused > 0) {
            snprintf(b, sizeof b, "The node refused %lu messages.", (unsigned long)refused);
            add_text(b);
        }
        if (dropped > 0) {
            snprintf(b, sizeof b, "The node dropped %lu events.", (unsigned long)dropped);
            add_text(b);
        }
    }
    end_sentence();
    say(K10_SAY_END_OF_REPORT);
    end_sentence();
    print_text();
}

void k10_report(void)
{
    begin();
    int warn_ids[8], warns = 0;

    say(K10_SAY_STATUS_REPORT);
    end_sentence();

    /* the K10 itself */
    say(K10_SAY_K10);
    say_uptime(deck_port_millis() / 1000u);
    float ct;
    if (chip_temp(&ct)) {
        say(K10_SAY_CHIP_TEMPERATURE);
        say_int((int)(ct + 0.5f));
        say(K10_SAY_DEGREES);
        end_sentence();
        if (ct > 70.0f) {
            warn_ids[warns++] = K10_SAY_CHIP_HOT;
        }
    }

    /* network */
    say(K10_SAY_NETWORK);
    wifi_ap_record_t ap;
    if (k10_wifi_connected() && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        say(K10_SAY_WIFI_CONNECTED);
        say(ap.rssi > -60 ? K10_SAY_SIGNAL_STRONG : ap.rssi > -72 ? K10_SAY_SIGNAL_FAIR : K10_SAY_SIGNAL_WEAK);
    } else {
        say(K10_SAY_WIFI_DOWN);
        warn_ids[warns++] = K10_SAY_NO_WIFI_WARN;
    }
    say(deck_time_authoritative() ? K10_SAY_TIME_SYNCED : K10_SAY_TIME_NOT_SYNCED);
    end_sentence();

    /* other compute modules */
    const deck_link_status_t *ls = deck_link_status();
    if (ls->up) {
        say(K10_SAY_LINK_UP);
        say(K10_SAY_PEER);
        const char *b = ls->peer_board;
        say(strstr(b, "simulator") || strstr(b, "host") ? K10_SAY_BOARD_SIMULATOR
            : strstr(b, "H573")                        ? K10_SAY_BOARD_H573
            : strstr(b, "N6")                          ? K10_SAY_BOARD_N6
                                                       : K10_SAY_BOARD_OTHER);
        say(K10_SAY_ROUND_TRIP);
        say_int((int)ls->rtt_ms);
        say(K10_SAY_MILLISECONDS);
    } else if (ls->attached) {
        say(K10_SAY_LINK_DOWN);
        warn_ids[warns++] = K10_SAY_LINK_WARN;
    } else {
        say(K10_SAY_LINK_OFF);
    }
    end_sentence();

    /* camera, sentry, vision */
    bool cam = k10_cam_ready();
    say(cam ? K10_SAY_CAMERA_ONLINE : K10_SAY_CAMERA_OFFLINE);
    if (!cam) {
        warn_ids[warns++] = K10_SAY_CAMERA_WARN;
    }
    say(k10_sentry_armed() ? K10_SAY_SENTRY_ARMED : K10_SAY_SENTRY_OFF);
    uint32_t total = k10_sentry_total();
    say_int((int)total);
    say(total == 1 ? K10_SAY_PHOTO : K10_SAY_PHOTOS);
    say(K10_SAY_TAKEN);
    const char *m = k10_vision_model();
    int seen = k10_vision_seen_count();
    if (strcmp(m, "off") == 0) {
        say(K10_SAY_VISION_OFF);
    } else if (seen >= 0) {
        say(K10_SAY_VISION);
        if (seen > 0) {
            say_int(seen);
            say(strcmp(m, "face") == 0 ? K10_SAY_FACE : strcmp(m, "cat") == 0 ? K10_SAY_CAT
                : strcmp(m, "dog") == 0 ? K10_SAY_DOG : K10_SAY_PERSON);
            say(K10_SAY_DETECTED);
        } else {
            say(K10_SAY_NOTHING_DETECTED);
        }
    }
    end_sentence();

    /* environment */
    k10_env_t e;
    k10_env_get(&e);
    if (e.th_ok || e.light_ok) {
        say(K10_SAY_ENVIRONMENT);
        if (e.th_ok) {
            say(K10_SAY_TEMPERATURE);
            say_dec1(e.temp_c);
            say(K10_SAY_DEGREES);
            say(K10_SAY_HUMIDITY);
            say_int((int)(e.rh + 0.5f));
            say(K10_SAY_PERCENT);
        }
        if (e.light_ok) {
            say(K10_SAY_LIGHT);
            say_int((int)(e.lux + 0.5f));
            say(K10_SAY_LUX);
        }
        if (e.moving) {
            say(K10_SAY_BOARD_MOVING);
        }
    } else {
        say(K10_SAY_SENSORS_OFFLINE);
        warn_ids[warns++] = K10_SAY_SENSOR_WARN;
    }
    end_sentence();

    /* memory and storage */
    unsigned in_kb = (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    unsigned ps_mb = (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / (1024 * 1024));
    say(K10_SAY_MEMORY);
    say(K10_SAY_INTERNAL);
    say_int((int)in_kb);
    say(K10_SAY_KILOBYTES);
    say(K10_SAY_FREE);
    say(K10_SAY_EXTERNAL);
    say_int((int)ps_mb);
    say(K10_SAY_MEGABYTES);
    say(K10_SAY_FREE);
    end_sentence();
    if (in_kb < 20) {
        warn_ids[warns++] = K10_SAY_MEMORY_LOW;
    }
    say(K10_SAY_STORAGE);
    nvs_stats_t st;
    if (nvs_get_stats(NULL, &st) == ESP_OK && st.total_entries > 0) {
        say(K10_SAY_SETTINGS);
        say_int((int)(st.used_entries * 100 / st.total_entries));
        say(K10_SAY_PERCENT);
        say(K10_SAY_USED);
    }
    say_int((int)k10_sentry_kept());
    say(K10_SAY_OF);
    say_int((int)k10_sentry_slots());
    say(K10_SAY_PHOTO_SLOTS);
    say(K10_SAY_NO_CARD);
    end_sentence();

    /* power: the K10 has no battery gauge yet */
    say(K10_SAY_BATTERY_NONE);
    end_sentence();

    /* summary */
    if (warns == 0) {
        say(K10_SAY_ALL_NOMINAL);
    } else {
        say(warns == 1 ? K10_SAY_WARNING : K10_SAY_WARNINGS);
        for (int i = 0; i < warns; i++) {
            say((k10_say_t)warn_ids[i]);
        }
    }
    end_sentence();
    say(K10_SAY_END_OF_REPORT);
    end_sentence();
    print_text();
}

/* ------------------------------------------------------------- shell */

/* A word from the command line matches a clip whose text, without its
 * punctuation and case, is the same: "say signal strong" */
static void norm(char *d, const char *s, size_t len)
{
    size_t o = 0;
    for (; *s && o + 1 < len; s++) {
        if (isalnum((unsigned char)*s) || *s == ' ') {
            d[o++] = (char)tolower((unsigned char)*s);
        }
    }
    while (o > 0 && d[o - 1] == ' ') {
        o--;
    }
    d[o] = '\0';
}

static void cmd_say(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "volume") == 0) {
        k10_say_volume(atoi(argv[2]));
        nvs_handle_t h;
        if (nvs_open("deck", NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_u8(h, "say_vol", (uint8_t)k10_say_get_volume());
            nvs_commit(h);
            nvs_close(h);
        }
        deck_printf("speech volume %d\r\n", k10_say_get_volume());
        return;
    }
    if (argc == 2 && strcmp(argv[1], "stop") == 0) {
        k10_say_stop();
        return;
    }
    if (argc == 1) {
        deck_printf("%d words and phrases, volume %d. Try: say status report 42, say volume 5\r\n",
                    K10_SAY_COUNT, k10_say_get_volume());
        return;
    }
    /* longest match first, up to 4 words per phrase */
    text_len = 0;
    text[0] = '\0';
    for (int i = 1; i < argc;) {
        char *end;
        long n = strtol(argv[i], &end, 10);
        if (*end == '\0') {
            say_int((int)n);
            i++;
            continue;
        }
        int took = 0;
        for (int w = 4; w >= 1 && !took; w--) {
            if (i + w > argc) {
                continue;
            }
            char want[96] = "", have[96];
            for (int k = 0; k < w; k++) {
                strncat(want, argv[i + k], sizeof want - strlen(want) - 2);
                if (k + 1 < w) {
                    strcat(want, " ");
                }
            }
            norm(want, want, sizeof want);
            for (int c = 0; c < K10_SAY_COUNT; c++) {
                norm(have, k10_clips[c].text, sizeof have);
                if (strcasecmp(have, want) == 0) {
                    say((k10_say_t)c);
                    took = w;
                    break;
                }
            }
        }
        if (!took) {
            deck_printf("say: no clip for \"%s\"\r\n", argv[i]);
            took = 1;
        }
        i += took;
    }
    deck_printf("saying: %s\r\n", text);
}

static void cmd_report(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "node") == 0) {
        k10_node_report();
    } else {
        k10_report();
    }
}

static const deck_cmd_t speech_cmds[] = {
    {"report", "spoken status report: report [node]", cmd_report},
    {"say", "speak: say <words/numbers> | volume 0-10 | stop", cmd_say},
};

void k10_speech_init(void)
{
    temperature_sensor_config_t tc = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 80);
    if (temperature_sensor_install(&tc, &tsens) != ESP_OK || temperature_sensor_enable(tsens) != ESP_OK) {
        tsens = NULL;
    }
    nvs_handle_t h;
    uint8_t v = 7;
    if (nvs_open("deck", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "say_vol", &v);
        nvs_close(h);
    }
    k10_say_volume(v);
    deck_shell_register(speech_cmds, 2);
}

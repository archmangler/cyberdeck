/* sentry: the K10 as a security or wildlife camera.
 *
 * While armed, a background task looks at the camera twice a second and
 * takes a JPEG photo when something happens:
 *   motion  something moves in the picture (a coarse 40x30 brightness grid
 *           compared with a slowly updated background)
 *   light   the whole picture gets much brighter or darker (lights on/off)
 *   shake   the K10 itself is moved (accelerometer): tamper alert
 *   sound   a loud noise on the microphone
 *   timer   every N minutes, for a time-lapse
 * The last SHOTS photos stay in PSRAM. They are listed by `sentry list`,
 * shown in the web gallery (password protected) and announced on the
 * console and over the deck link. Settings and the armed state are saved,
 * so a sentry left in the field re-arms after a power cut. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "img_converters.h"
#include "mbedtls/base64.h"
#include "nvs.h"

#include "deck.h"
#include "deck_link.h"
#include "deck_port.h"
#include "k10_board.h"

#define SHOTS 40
#define GRID_W 40
#define GRID_H 30
#define CELLS (GRID_W * GRID_H)
#define LOOK_MS 500
#define WARMUP_FRAMES 8      /* let exposure settle after arming */
#define CELL_DIFF 22         /* brightness change (0-255) that marks a cell as changed */
#define LIGHT_JUMP 45        /* mean brightness change that counts as a light change */
#define SOUND_DB10 (-200)    /* -20 dBFS */
#define JPEG_QUALITY 80
#define SCREEN_SLEEP_MS 30000u

typedef struct {
    uint8_t *jpg;
    size_t len;
    uint32_t id;
    char when[28];
    const char *why;
} shot_t;

typedef struct {
    uint8_t armed, sens, motion, shake, sound, light, ai;
    uint16_t every_min, cooldown_s;
} settings_t;

static settings_t cfg = {.armed = 0, .sens = 5, .motion = 1, .shake = 1, .sound = 0, .light = 1, .every_min = 0, .cooldown_s = 5, .ai = 0};
static const uint8_t sens_cells[10] = {0, 80, 50, 32, 22, 15, 10, 7, 5, 3};

static SemaphoreHandle_t lock;
static shot_t shots[SHOTS];
static uint32_t next_id = 1, total, ignored;
static volatile bool snap_req;
static volatile uint32_t announced, last_changed;  /* for the main loop and the screen */
static volatile bool cam_failed, cam_fail_note;
static TaskHandle_t task;

/* ------------------------------------------------------------ settings */

static void save(void)
{
    nvs_handle_t h;
    if (nvs_open("deck", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "sentry", &cfg, sizeof cfg);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void load(void)
{
    nvs_handle_t h;
    settings_t s;
    size_t len = sizeof s;
    if (nvs_open("deck", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "sentry", &s, &len) == ESP_OK && len == sizeof s && s.sens >= 1 && s.sens <= 9) {
            cfg = s;
        }
        nvs_close(h);
    }
}

/* -------------------------------------------------------------- shots */

static void store(const camera_fb_t *fb, const char *why)
{
    uint8_t *jpg = NULL;
    size_t len = 0;
    if (!fmt2jpg(fb->buf, fb->len, fb->width, fb->height, fb->format, JPEG_QUALITY, &jpg, &len)) {
        return;
    }
    uint8_t *keep = jpg; /* the converter allocates in PSRAM when it has it */
    xSemaphoreTake(lock, portMAX_DELAY);
    shot_t *s = &shots[(next_id - 1) % SHOTS];
    free(s->jpg);
    s->jpg = keep;
    s->len = len;
    s->id = next_id++;
    s->why = why;
    if (!deck_time_format(s->when, sizeof s->when)) {
        snprintf(s->when, sizeof s->when, "uptime %lus", (unsigned long)(deck_port_millis() / 1000u));
    }
    total++;
    xSemaphoreGive(lock);
}

/* Copies the photo out (PSRAM), so the caller can send it without holding the lock. */
static uint8_t *copy_shot(uint32_t id, size_t *len)
{
    uint8_t *out = NULL;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (id == 0) {
        id = next_id - 1; /* latest */
    }
    shot_t *s = id >= 1 ? &shots[(id - 1) % SHOTS] : NULL;
    if (s != NULL && s->jpg != NULL && s->id == id) {
        out = heap_caps_malloc(s->len, MALLOC_CAP_SPIRAM);
        if (out != NULL) {
            memcpy(out, s->jpg, s->len);
            *len = s->len;
        }
    }
    xSemaphoreGive(lock);
    return out;
}

/* ---------------------------------------------------------- detection */

/* Average brightness of each grid cell, from a sample of its pixels.
 * The camera's RGB565 is big-endian. */
static bool grid_of(const camera_fb_t *fb, uint8_t *g)
{
    if (fb->format != PIXFORMAT_RGB565 || fb->width < GRID_W * 2 || fb->height < GRID_H * 2) {
        return false;
    }
    int cw = fb->width / GRID_W, ch = fb->height / GRID_H;
    for (int gy = 0; gy < GRID_H; gy++) {
        for (int gx = 0; gx < GRID_W; gx++) {
            unsigned sum = 0, n = 0;
            for (int y = gy * ch; y < gy * ch + ch; y += 2) {
                const uint8_t *p = fb->buf + ((size_t)y * fb->width + (size_t)gx * cw) * 2;
                for (int x = 0; x < cw; x += 2, p += 4) {
                    unsigned r = p[0] & 0xF8, gr = ((p[0] & 0x07) << 5) | ((p[1] & 0xE0) >> 3), b = (p[1] & 0x1F) << 3;
                    sum += (r * 77 + gr * 150 + b * 29) >> 8;
                    n++;
                }
            }
            g[gy * GRID_W + gx] = (uint8_t)(n ? sum / n : 0);
        }
    }
    return true;
}

static void sentry_task(void *arg)
{
    (void)arg;
    uint8_t *bg = heap_caps_malloc(CELLS, MALLOC_CAP_SPIRAM), *cur = heap_caps_malloc(CELLS, MALLOC_CAP_SPIRAM);
    if (bg == NULL || cur == NULL) {
        vTaskDelete(NULL);
    }
    uint32_t frames = 0, last_shot = 0, last_timer = deck_port_millis();
    bool was_armed = false, was_moving = false;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(LOOK_MS));
        bool want_snap = snap_req;
        if (!cfg.armed && !want_snap) {
            was_armed = false;
            continue;
        }
        if (!k10_cam_start()) {
            if (!cam_failed) {
                cam_fail_note = true; /* printed by the main loop */
            }
            cam_failed = true;
            snap_req = false;
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        cam_failed = false;
        camera_fb_t *fb = esp_camera_fb_get();
        if (fb == NULL) {
            continue;
        }
        uint32_t now = deck_port_millis();
        const char *why = NULL;
        if (want_snap) {
            snap_req = false;
            why = "manual";
        }
        if (cfg.armed) {
            if (!was_armed) {
                was_armed = true;
                frames = 0;
                last_timer = now;
            }
            bool have = grid_of(fb, cur);
            if (have && frames == 0) {
                memcpy(bg, cur, CELLS);
            }
            frames++;
            unsigned changed = 0;
            int mean = 0;
            if (have) {
                for (int i = 0; i < CELLS; i++) {
                    int d = (int)cur[i] - (int)bg[i];
                    mean += d;
                    changed += (unsigned)(abs(d) > CELL_DIFF);
                    bg[i] = (uint8_t)((int)bg[i] + (d / 8 != 0 ? d / 8 : (d > 0) - (d < 0))); /* slow background */
                }
                mean /= CELLS;
            }
            last_changed = changed;
            k10_env_t e;
            k10_env_get(&e);
            bool settled = frames > WARMUP_FRAMES;
            bool cooled = last_shot == 0 || now - last_shot >= (uint32_t)cfg.cooldown_s * 1000u;
            if (why == NULL && settled && cooled) {
                if (cfg.light && abs(mean) >= LIGHT_JUMP) {
                    why = "light";
                    memcpy(bg, cur, CELLS); /* the new lighting is the new normal */
                } else if (cfg.motion && changed >= sens_cells[cfg.sens]) {
                    why = "motion";
                } else if (cfg.shake && e.moving && !was_moving) {
                    why = "shake";
                } else if (cfg.sound && k10_audio_level_db10() > SOUND_DB10) {
                    why = "sound";
                } else if (cfg.every_min != 0 && now - last_timer >= (uint32_t)cfg.every_min * 60000u) {
                    why = "timer";
                }
            }
            was_moving = e.moving;
            /* AI filter: motion and light only count if the vision model
             * finds what it looks for (person, face, cat or dog). */
            if (cfg.ai && why != NULL && (strcmp(why, "motion") == 0 || strcmp(why, "light") == 0)) {
                k10_det_t det[8];
                int n = k10_vision_detect(fb, det, 8, NULL);
                if (n > 0) {
                    why = k10_vision_model();
                    for (int i = 0; i < n; i++) {
                        k10_vision_draw_box(fb->buf, fb->width, fb->height, &det[i], K10_RGB565(255, 160, 0));
                    }
                } else if (n == 0) {
                    why = NULL;
                    ignored++;
                    last_shot = now; /* do not re-check every frame of the same movement */
                }
            }
            if (why != NULL && strcmp(why, "timer") == 0) {
                last_timer = now;
            }
        }
        if (why != NULL) {
            store(fb, why);
            if (strcmp(why, "manual") != 0) {
                last_shot = now;
            }
        }
        esp_camera_fb_return(fb);
    }
}

/* ---------------------------------------------------------- main loop */

void k10_sentry_poll(void)
{
    if (cam_fail_note) {
        cam_fail_note = false;
        deck_puts("sentry: camera not available, run cam for the reason\r\n");
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    uint32_t newest = next_id - 1;
    char line[96] = "";
    if (newest != announced && newest >= 1) {
        const shot_t *s = &shots[(newest - 1) % SHOTS];
        snprintf(line, sizeof line, "sentry: photo %lu, %s, %s\r\n", (unsigned long)s->id, s->why, s->when);
        if (deck_link_status()->up) {
            deck_link_send_event(DECK_EV_USER, DECK_SRC_SENTRY, s->id);
        }
        deck_event_post(DECK_EV_USER, DECK_SRC_SENTRY, s->id);
    }
    announced = newest;
    xSemaphoreGive(lock);
    if (line[0] != '\0') {
        deck_puts(line);
    }
}

void k10_sentry_set(bool armed)
{
    if (cfg.armed != armed) {
        cfg.armed = armed;
        save();
    }
}

void k10_sentry_snap(void) { snap_req = true; }

bool k10_sentry_armed(void) { return cfg.armed; }
uint32_t k10_sentry_total(void) { return total; }
uint32_t k10_sentry_slots(void) { return SHOTS; }
uint32_t k10_sentry_kept(void)
{
    uint32_t n = 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    for (int i = 0; i < SHOTS; i++) {
        n += shots[i].jpg != NULL;
    }
    xSemaphoreGive(lock);
    return n;
}

/* --------------------------------------------------------------- shell */

static void on_off(const char *name, uint8_t *flag, int argc, char **argv)
{
    if (argc == 3) {
        *flag = strcmp(argv[2], "on") == 0;
        save();
    }
    deck_printf("sentry %s trigger %s\r\n", name, *flag ? "on" : "off");
}

static void print_status(void)
{
    deck_printf("sentry %s%s, %lu photos (%lu kept)\r\n", cfg.armed ? "armed" : "off", cam_failed ? ", camera failed" : "",
                (unsigned long)total, (unsigned long)(total < SHOTS ? total : SHOTS));
    deck_printf("triggers: motion %s (sens %u), light %s, shake %s, sound %s, timer %s",
                cfg.motion ? "on" : "off", cfg.sens, cfg.light ? "on" : "off", cfg.shake ? "on" : "off",
                cfg.sound ? "on" : "off", cfg.every_min ? "" : "off");
    if (cfg.every_min) {
        deck_printf("every %u min", cfg.every_min);
    }
    deck_printf("\r\ncooldown %u s, AI filter %s", cfg.cooldown_s, cfg.ai ? k10_vision_model() : "off");
    if (cfg.ai) {
        deck_printf(" (%lu movements ignored)", (unsigned long)ignored);
    }
    deck_puts("\r\n");
}

static void cmd_sentry(int argc, char **argv)
{
    const char *a = argc > 1 ? argv[1] : "";
    if (strcmp(a, "on") == 0 || strcmp(a, "off") == 0) {
        k10_sentry_set(a[1] == 'n');
        print_status();
    } else if (strcmp(a, "snap") == 0) {
        k10_sentry_snap();
        deck_puts("sentry: taking a photo\r\n");
    } else if (strcmp(a, "sens") == 0 && argc == 3 && atoi(argv[2]) >= 1 && atoi(argv[2]) <= 9) {
        cfg.sens = (uint8_t)atoi(argv[2]);
        save();
        print_status();
    } else if (strcmp(a, "every") == 0 && argc == 3) {
        cfg.every_min = (uint16_t)atoi(argv[2]);
        save();
        print_status();
    } else if (strcmp(a, "cooldown") == 0 && argc == 3) {
        cfg.cooldown_s = (uint16_t)atoi(argv[2]);
        save();
        print_status();
    } else if (strcmp(a, "motion") == 0) {
        on_off("motion", &cfg.motion, argc, argv);
    } else if (strcmp(a, "ai") == 0) {
        if (argc == 3 && strcmp(argv[2], "off") != 0) {
            if (strcmp(argv[2], "on") != 0 && !k10_vision_select(argv[2])) {
                deck_puts("usage: sentry ai on|off|person|face|cat|dog\r\n");
                return;
            }
            cfg.ai = 1;
        } else if (argc == 3) {
            cfg.ai = 0;
        }
        save();
        print_status();
    } else if (strcmp(a, "light") == 0) {
        on_off("light", &cfg.light, argc, argv);
    } else if (strcmp(a, "shake") == 0) {
        on_off("shake", &cfg.shake, argc, argv);
    } else if (strcmp(a, "sound") == 0) {
        if (argc == 3 && strcmp(argv[2], "on") == 0) {
            k10_audio_start();
        }
        on_off("sound", &cfg.sound, argc, argv);
    } else if (strcmp(a, "list") == 0) {
        xSemaphoreTake(lock, portMAX_DELAY);
        for (uint32_t id = next_id > SHOTS ? next_id - SHOTS : 1; id < next_id; id++) {
            const shot_t *s = &shots[(id - 1) % SHOTS];
            if (s->jpg == NULL) {
                continue;
            }
            deck_printf("%4lu  %-6s  %s  %u KB\r\n", (unsigned long)s->id, s->why, s->when, (unsigned)((s->len + 512) / 1024));
        }
        xSemaphoreGive(lock);
        if (next_id == 1) {
            deck_puts("no photos yet\r\n");
        }
    } else if (strcmp(a, "clear") == 0) {
        xSemaphoreTake(lock, portMAX_DELAY);
        for (int i = 0; i < SHOTS; i++) {
            free(shots[i].jpg);
            shots[i].jpg = NULL;
            shots[i].id = 0;
        }
        xSemaphoreGive(lock);
        deck_puts("sentry: photos cleared\r\n");
    } else if (argc == 1) {
        print_status();
    } else {
        deck_puts("usage: sentry [on|off|snap|list|clear|sens 1-9|every <min>|cooldown <s>|\r\n"
                  "               motion|light|shake|sound on|off|ai on|off|person|face|cat|dog]\r\n");
    }
}

static const deck_cmd_t sentry_cmds[] = {
    {"sentry", "security/wildlife camera: sentry [on|off|snap|list|...]", cmd_sentry},
};

/* ----------------------------------------------------------------- web */

/* Photos need the deck password (HTTP basic auth, any user name). Plain
 * HTTP, so only on a network you trust. */
static bool authorised(httpd_req_t *req)
{
    char hdr[160], dec[100];
    size_t n = 0;
    if (k10_pw_exists() && httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof hdr) == ESP_OK &&
        strncmp(hdr, "Basic ", 6) == 0 &&
        mbedtls_base64_decode((unsigned char *)dec, sizeof dec - 1, &n, (const unsigned char *)hdr + 6, strlen(hdr + 6)) == 0) {
        dec[n] = '\0';
        char *colon = strchr(dec, ':');
        if (colon != NULL && k10_pw_check(colon + 1)) {
            return true;
        }
    }
    if (!k10_pw_exists()) {
        httpd_resp_set_status(req, "403 Forbidden");
        httpd_resp_sendstr(req, "Set a deck password first: passwd <password> on the K10.");
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(500)); /* slow down guessing */
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"DeckOS sentry\"");
    httpd_resp_sendstr(req, "password required");
    return false;
}

static esp_err_t send_jpg(httpd_req_t *req, uint8_t *jpg, size_t len)
{
    if (jpg == NULL) {
        httpd_resp_send_404(req);
        return ESP_OK;
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, (const char *)jpg, (ssize_t)len);
    heap_caps_free(jpg);
    return err;
}

static esp_err_t get_shot(httpd_req_t *req)
{
    if (!authorised(req)) {
        return ESP_OK;
    }
    char q[32], v[12];
    uint32_t id = 0;
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK && httpd_query_key_value(q, "id", v, sizeof v) == ESP_OK) {
        id = (uint32_t)strtoul(v, NULL, 10);
    }
    size_t len = 0;
    uint8_t *jpg = copy_shot(id, &len);
    return send_jpg(req, jpg, len);
}

/* A fresh photo, taken now, not kept. */
static esp_err_t get_live(httpd_req_t *req)
{
    if (!authorised(req)) {
        return ESP_OK;
    }
    if (!k10_cam_start()) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb != NULL) {
        esp_camera_fb_return(fb); /* drop a possibly stale frame */
        fb = esp_camera_fb_get();
    }
    uint8_t *jpg = NULL;
    size_t len = 0;
    bool ok = fb != NULL && fmt2jpg(fb->buf, fb->len, fb->width, fb->height, fb->format, JPEG_QUALITY, &jpg, &len);
    if (fb != NULL) {
        esp_camera_fb_return(fb);
    }
    if (!ok) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, (const char *)jpg, (ssize_t)len);
    free(jpg);
    return err;
}

/* The list of kept photos, newest first, as HTML or JSON. Built in chunks. */
static esp_err_t send_list(httpd_req_t *req, bool json)
{
    if (!authorised(req)) {
        return ESP_OK;
    }
    char line[640];
    httpd_resp_set_type(req, json ? "application/json" : "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (json) {
        snprintf(line, sizeof line, "{\"armed\":%s,\"total\":%lu,\"shots\":[", cfg.armed ? "true" : "false", (unsigned long)total);
    } else {
        snprintf(line, sizeof line,
                 "<!DOCTYPE html><html><head><meta charset=utf-8><meta http-equiv=refresh content=10>"
                 "<meta name=viewport content='width=device-width'><title>DeckOS sentry</title>"
                 "<style>body{background:#000;color:#0f0;font:14px monospace;margin:1.5em}"
                 "figure{display:inline-block;margin:6px}img{width:320px;border:1px solid #070}"
                 "a{color:#0f0}</style></head><body><h3>sentry: %s, %lu photos &middot; "
                 "<a href=/sentry/live.jpg>live photo</a> &middot; <a href=/>status</a></h3>",
                 cfg.armed ? "armed" : "off", (unsigned long)total);
    }
    httpd_resp_sendstr_chunk(req, line);
    bool first = true;
    for (uint32_t id = next_id - 1; id >= 1 && id + SHOTS >= next_id; id--) {
        xSemaphoreTake(lock, portMAX_DELAY);
        const shot_t *s = &shots[(id - 1) % SHOTS];
        bool have = s->jpg != NULL && s->id == id;
        if (have && json) {
            snprintf(line, sizeof line, "%s{\"id\":%lu,\"why\":\"%s\",\"when\":\"%s\",\"bytes\":%u}", first ? "" : ",",
                     (unsigned long)s->id, s->why, s->when, (unsigned)s->len);
        } else if (have) {
            snprintf(line, sizeof line,
                     "<figure><a href='/sentry/shot.jpg?id=%lu'><img loading=lazy src='/sentry/shot.jpg?id=%lu'></a>"
                     "<figcaption>#%lu %s &middot; %s</figcaption></figure>",
                     (unsigned long)s->id, (unsigned long)s->id, (unsigned long)s->id, s->why, s->when);
        }
        xSemaphoreGive(lock);
        if (have) {
            httpd_resp_sendstr_chunk(req, line);
            first = false;
        }
    }
    httpd_resp_sendstr_chunk(req, json ? "]}" : (first ? "<p>no photos yet</p></body></html>" : "</body></html>"));
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t get_gallery(httpd_req_t *req) { return send_list(req, false); }
static esp_err_t get_json(httpd_req_t *req) { return send_list(req, true); }

void k10_sentry_web(void *httpd)
{
    httpd_handle_t h = httpd;
    static const httpd_uri_t uris[] = {
        {.uri = "/sentry", .method = HTTP_GET, .handler = get_gallery},
        {.uri = "/sentry.json", .method = HTTP_GET, .handler = get_json},
        {.uri = "/sentry/shot.jpg", .method = HTTP_GET, .handler = get_shot},
        {.uri = "/sentry/live.jpg", .method = HTTP_GET, .handler = get_live},
    };
    for (size_t i = 0; i < sizeof uris / sizeof uris[0]; i++) {
        httpd_register_uri_handler(h, &uris[i]);
    }
}

/* ---------------------------------------------------------- sentry app */

#define GREEN K10_RGB565(0, 255, 0)
#define DIM K10_RGB565(0, 120, 0)
#define AMBER K10_RGB565(255, 160, 0)
#define RED K10_RGB565(255, 40, 40)
#define BLACK 0

static uint32_t drawn_ms, active_ms;
static bool dark;

static void draw(void)
{
    char s[40];
    k10_lcd_text_big(8, 40, cfg.armed ? "ARMED   " : "OFF     ", cfg.armed ? RED : GREEN, BLACK, 3);
    snprintf(s, sizeof s, "%lu photos  ", (unsigned long)total);
    k10_lcd_text_big(8, 100, s, GREEN, BLACK, 2);
    xSemaphoreTake(lock, portMAX_DELAY);
    const shot_t *l = &shots[(next_id + SHOTS - 2) % SHOTS];
    if (next_id > 1 && l->jpg != NULL) {
        snprintf(s, sizeof s, "last: #%lu %-6s", (unsigned long)l->id, l->why);
        k10_lcd_text(8, 140, s, AMBER, BLACK);
        snprintf(s, sizeof s, "%.19s", l->when);
        k10_lcd_text(8, 156, s, DIM, BLACK);
    }
    xSemaphoreGive(lock);
    /* motion meter: changed grid cells against the trigger level */
    unsigned lvl = sens_cells[cfg.sens], c = cfg.armed ? last_changed : 0;
    unsigned w = c * 112 / (lvl ? lvl : 1);
    w = w > 224 ? 224 : w;
    k10_lcd_fill(8, 184, (int)w, 10, c >= lvl ? RED : GREEN);
    k10_lcd_fill(8 + (int)w, 184, 224 - (int)w, 10, K10_RGB565(0, 40, 0));
    k10_lcd_fill(8 + 112, 180, 1, 18, AMBER); /* the trigger level */
    snprintf(s, sizeof s, "motion %-3u sens %u   ", c, cfg.sens);
    k10_lcd_text(8, 202, s, DIM, BLACK);
    snprintf(s, sizeof s, "%s%s%s%s%s%s", cfg.ai ? "AI " : "", cfg.motion ? "motion " : "", cfg.light ? "light " : "", cfg.shake ? "shake " : "",
             cfg.sound ? "sound " : "", cfg.every_min ? "timer" : "");
    k10_lcd_text(8, 222, s, DIM, BLACK);
    if (cam_failed) {
        k10_lcd_text(8, 240, "camera failed", RED, BLACK);
    }
}

static void enter(void)
{
    k10_screen_claim(true);
    k10_lcd_fill(0, 0, K10_LCD_W, K10_LCD_H, BLACK);
    k10_lcd_text(8, 12, "-- sentry --", GREEN, BLACK);
    k10_lcd_text(8, 268, "A arm/disarm  B photo", DIM, BLACK);
    k10_lcd_text(8, 284, "screen sleeps when armed", DIM, BLACK);
    k10_lcd_text(8, 300, "hold A: home", DIM, BLACK);
    active_ms = drawn_ms = deck_port_millis();
    dark = false;
    draw();
}

static void tick(uint32_t now)
{
    if (now - drawn_ms >= 500u && !dark) {
        drawn_ms = now;
        draw();
    }
    if (cfg.armed && !dark && now - active_ms >= SCREEN_SLEEP_MS) {
        dark = true; /* saves power and does not light up the scene */
        k10_backlight(false);
    }
}

static void event(const deck_event_t *ev)
{
    if (ev->type != DECK_EV_BUTTON) {
        return;
    }
    active_ms = deck_port_millis();
    if (dark) { /* the first press only wakes the screen */
        dark = false;
        k10_backlight(true);
        return;
    }
    if (ev->source == 0) {
        k10_sentry_set(!cfg.armed);
    } else if (ev->source == 1) {
        k10_sentry_snap();
    }
    draw();
}

static void exit_app(void)
{
    if (dark) {
        k10_backlight(true);
    }
    k10_screen_claim(false);
}

static int init(void)
{
    lock = xSemaphoreCreateMutex();
    load();
    /* Stack in PSRAM: internal RAM is scarce, and this task never writes flash. */
    xTaskCreatePinnedToCoreWithCaps(sentry_task, "deck_sentry", 8192, NULL, 2, &task, 0, MALLOC_CAP_SPIRAM);
    if (cfg.armed) {
        deck_puts("sentry: armed (saved setting)\r\n");
    }
    if (cfg.sound) {
        k10_audio_start();
    }
    return deck_shell_register(sentry_cmds, 1);
}

const deck_app_t sentry_app = {
    .name = "sentry",
    .summary = "security / wildlife camera",
    .init = init,
    .enter = enter,
    .tick = tick,
    .event = event,
    .exit = exit_app,
};

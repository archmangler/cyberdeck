/* vision: live camera with on-device detection boxes.
 *   A: next model (person, face, cat, dog)   B: take a photo (sentry)
 *   hold A: home
 * Shell: vision [person|face|cat|dog|off|once]
 *
 * A background task grabs a frame, runs the model and prepares the
 * 240x240 view with boxes; the main loop only copies it to the screen.
 * What it sees is announced on the console, sent over the deck link as a
 * DECK_SRC_VISION event and added to the telemetry, so a bigger board (the
 * N6) can be asked to look closer. */
#include <stdio.h>
#include <string.h>

#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"

#include "deck.h"
#include "deck_link.h"
#include "deck_port.h"
#include "k10_board.h"

#define VIEW 240
#define BAND 16
#define MAXDET 8
#define GREEN K10_RGB565(0, 255, 0)
#define DIM K10_RGB565(0, 120, 0)
#define AMBER K10_RGB565(255, 160, 0)
#define BLACK 0

static uint8_t *view;          /* VIEW x VIEW RGB565 (big-endian), PSRAM */
static uint16_t *band;         /* DMA band for the LCD */
static volatile bool live, frame_ready, once_req;
static volatile int seen_n = -1, last_ms;
static volatile uint32_t fps_x10;
static int announced_n;
static char seen_text[48] = "nothing yet";
static volatile bool seen_changed;

static void vision_task(void *arg)
{
    (void)arg;
    k10_det_t det[MAXDET];
    uint32_t frames = 0, t_start = deck_port_millis();
    for (;;) {
        if (!live && !once_req) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (live && frame_ready) { /* the screen has not taken the last one */
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        if (!k10_cam_start()) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        camera_fb_t *fb = esp_camera_fb_get();
        if (fb == NULL) {
            continue;
        }
        uint32_t ms = 0;
        int n = k10_vision_detect(fb, det, MAXDET, &ms);
        last_ms = (int)ms;
        if (live && view != NULL && fb->width >= VIEW && fb->height >= VIEW) {
            int x0 = (int)(fb->width - VIEW) / 2;
            for (int y = 0; y < VIEW; y++) {
                memcpy(view + (size_t)y * VIEW * 2, fb->buf + ((size_t)y * fb->width + x0) * 2, VIEW * 2);
            }
            for (int i = 0; i < n; i++) {
                k10_det_t d = det[i];
                d.x0 -= x0;
                d.x1 -= x0;
                k10_vision_draw_box(view, VIEW, VIEW, &d, K10_RGB565(255, 160, 0));
            }
            frame_ready = true;
        }
        esp_camera_fb_return(fb);
        if (n != seen_n || once_req) {
            float best = 0;
            for (int i = 0; i < n; i++) {
                best = det[i].score > best ? det[i].score : best;
            }
            if (n > 0) {
                snprintf(seen_text, sizeof seen_text, "%s x%d (%d%%)", k10_vision_model(), n, (int)(best * 100));
            } else {
                snprintf(seen_text, sizeof seen_text, n == 0 ? "no %s" : "vision off", k10_vision_model());
            }
            seen_n = n;
            seen_changed = true;
            once_req = false;
        }
        frames++;
        uint32_t now = deck_port_millis();
        if (now - t_start >= 2000) {
            fps_x10 = frames * 10000u / (now - t_start);
            frames = 0;
            t_start = now;
        }
    }
}

/* ------------------------------------------------------------ main loop */

/* Announce arrivals and departures, not every flicker: the detector can
 * miss a frame or two, so "gone" needs GONE_MS without a detection. */
#define GONE_MS 3000u

void k10_vision_poll(void)
{
    static uint32_t last_hit_ms;
    static bool present;
    uint32_t now = deck_port_millis();
    int n = seen_n;
    if (seen_changed) {
        seen_changed = false;
        if (n > 0) {
            last_hit_ms = now;
            if (!present) {
                present = true;
                deck_printf("vision: %s\r\n", seen_text);
                if (deck_link_status()->up) {
                    deck_link_send_event(DECK_EV_USER, DECK_SRC_VISION, (uint32_t)n);
                }
            }
        }
    }
    if (n > 0) {
        last_hit_ms = now; /* still there */
    }
    if (present && n <= 0 && now - last_hit_ms >= GONE_MS) {
        present = false;
        deck_printf("vision: no %s now\r\n", k10_vision_model());
    }
    announced_n = present ? 1 : 0;
}

size_t k10_vision_telem(char *buf, size_t len)
{
    if (seen_n < 0) {
        return 0;
    }
    int n = snprintf(buf, len, " seen=%s:%d", k10_vision_model(), seen_n);
    return n < 0 ? 0 : ((size_t)n < len ? (size_t)n : len - 1);
}

const char *k10_vision_seen(void) { return seen_text; }
int k10_vision_seen_count(void) { return seen_n; }

/* --------------------------------------------------------------- app */

static void status(void)
{
    char s[40];
    snprintf(s, sizeof s, "%-7s %4d ms %2lu.%lu fps ", k10_vision_model(), last_ms, (unsigned long)(fps_x10 / 10),
             (unsigned long)(fps_x10 % 10));
    k10_lcd_text(4, 248, s, GREEN, BLACK);
    snprintf(s, sizeof s, "%-28.28s", seen_text);
    k10_lcd_text(4, 266, s, seen_n > 0 ? AMBER : DIM, BLACK);
}

static void enter(void)
{
    k10_screen_claim(true);
    k10_lcd_fill(0, 0, K10_LCD_W, K10_LCD_H, BLACK);
    k10_lcd_text(4, 286, "A model  B photo", DIM, BLACK);
    k10_lcd_text(4, 302, "hold A: home", DIM, BLACK);
    if (view == NULL) {
        view = heap_caps_malloc(VIEW * VIEW * 2, MALLOC_CAP_SPIRAM);
    }
    band = k10_cam_band(); /* 240 x 16, allocated at boot with the camera */
    if (view == NULL || band == NULL) {
        char s[40];
        snprintf(s, sizeof s, "no %s memory", view == NULL ? "PSRAM" : "camera");
        k10_lcd_text(4, 100, s, AMBER, BLACK);
        live = false;
        return;
    }
    k10_lcd_text(4, 100, "loading model...", GREEN, BLACK);
    frame_ready = false;
    live = true;
    status();
}

static uint32_t status_ms;

static void tick(uint32_t now)
{
    if (frame_ready) {
        for (int y = 0; y < VIEW; y += BAND) {
            memcpy(band, view + (size_t)y * VIEW * 2, VIEW * BAND * 2);
            k10_lcd_blit(0, y, VIEW, BAND, band);
        }
        frame_ready = false;
    }
    if (now - status_ms >= 500) {
        status_ms = now;
        status();
    }
}

static void event(const deck_event_t *ev)
{
    if (ev->type != DECK_EV_BUTTON) {
        return;
    }
    if (ev->source == 0) {
        k10_vision_next();
        seen_n = -1;
        snprintf(seen_text, sizeof seen_text, "loading %s...", k10_vision_model());
        status();
    } else if (ev->source == 1) {
        k10_sentry_snap();
    }
}

static void exit_app(void)
{
    live = false;
    k10_screen_claim(false);
}

/* ------------------------------------------------------------- shell */

static void cmd_vision(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "once") == 0) {
        once_req = true; /* the task looks once, the main loop announces it */
        for (int i = 0; i < 60 && once_req; i++) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        deck_printf("vision: %s, %d ms\r\n", seen_text, last_ms);
        return;
    }
    if (argc == 2 && !k10_vision_select(argv[1])) {
        deck_puts("usage: vision [person|face|cat|dog|off|once]\r\n");
        return;
    }
    deck_printf("vision model %s, last: %s, %d ms per frame\r\n", k10_vision_model(), seen_text, last_ms);
    deck_printf("memory: internal %u KB free (largest block %u KB), PSRAM %u KB free\r\n",
                (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
                (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}

static const deck_cmd_t vision_cmds[] = {
    {"vision", "on-device detection: vision [person|face|cat|dog|off|once]", cmd_vision},
};

static int init(void)
{
    k10_vision_init();
    /* Stack in PSRAM: internal RAM is scarce, and this task never writes flash. */
    xTaskCreatePinnedToCoreWithCaps(vision_task, "deck_vision", 8192, NULL, 2, NULL, 1, MALLOC_CAP_SPIRAM);
    return deck_shell_register(vision_cmds, 1);
}

const deck_app_t vision_app = {
    .name = "vision",
    .summary = "on-device object detection",
    .init = init,
    .enter = enter,
    .tick = tick,
    .event = event,
    .exit = exit_app,
};

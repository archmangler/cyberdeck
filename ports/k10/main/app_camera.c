/* camera: live preview from the K10's GC2145 on the screen, with FPS.
 *   A: freeze / unfreeze   B: flip the image   hold A: home
 * Shell: cam [flip|mirror|swap|exposure <0-255>] */
#include <stdlib.h>
#include <string.h>

#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "deck.h"
#include "deck_port.h"
#include "k10_board.h"

#define VIEW 240                 /* square preview, cropped from QVGA 320x240 */
#define BAND 16
#define STATUS_Y 256
#define GREEN K10_RGB565(0, 255, 0)
#define DIM K10_RGB565(0, 120, 0)
#define BLACK 0

static const char *TAG = "camera";
static bool cam_ready, frozen, swap_bytes, flip, quiet;
static char cam_err[96];
static uint16_t *band;
static uint32_t frames, fps_x10, fps_start;

static bool cam_init_locked(void)
{
    if (cam_ready) {
        return true;
    }
    camera_config_t cfg = {
        .pin_pwdn = -1,
        .pin_reset = -1, /* reset is on the IO expander, released at boot */
        .pin_xclk = K10_CAM_XCLK,
        .pin_sccb_sda = -1, /* -1: use the already-running I2C bus on port 0 */
        .pin_sccb_scl = -1,
        .sccb_i2c_port = 0,
        .pin_d7 = K10_CAM_D7,
        .pin_d6 = K10_CAM_D6,
        .pin_d5 = K10_CAM_D5,
        .pin_d4 = K10_CAM_D4,
        .pin_d3 = K10_CAM_D3,
        .pin_d2 = K10_CAM_D2,
        .pin_d1 = K10_CAM_D1,
        .pin_d0 = K10_CAM_D0,
        .pin_vsync = K10_CAM_VSYNC,
        .pin_href = K10_CAM_HREF,
        .pin_pclk = K10_CAM_PCLK,
        .xclk_freq_hz = 20000000,
        .ledc_timer = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,
        .pixel_format = PIXFORMAT_RGB565,
        .frame_size = FRAMESIZE_QVGA,
        .fb_count = 2,
        .fb_location = CAMERA_FB_IN_PSRAM,
        .grab_mode = CAMERA_GRAB_LATEST,
    };
    esp_err_t err = esp_camera_init(&cfg);
    if (err != ESP_OK) {
        /* Usually memory: the camera needs internal DMA RAM, which the
         * speech models and Wi-Fi also use. Report what was left. */
        snprintf(cam_err, sizeof cam_err, "%s, largest free DMA block %u bytes", esp_err_to_name(err),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        if (quiet) {
            ESP_LOGE(TAG, "camera init failed: %s", cam_err);
        } else {
            deck_printf("camera init failed: %s\r\n", cam_err);
        }
        return false;
    }
    cam_err[0] = '\0';
    /* Tuning from the k10-lua firmware: shorter vertical blanking (12 -> 14
     * fps) and a lower start exposure for indoor scenes. */
    k10_i2c_write_reg(K10_CAM_SCCB_ADDR, 0xFE, 0x00);
    k10_i2c_write_reg(K10_CAM_SCCB_ADDR, 0x07, 0x00);
    k10_i2c_write_reg(K10_CAM_SCCB_ADDR, 0x08, 0x80);
    k10_i2c_write_reg(K10_CAM_SCCB_ADDR, 0xFE, 0x01);
    k10_i2c_write_reg(K10_CAM_SCCB_ADDR, 0x13, 0x30);
    k10_i2c_write_reg(K10_CAM_SCCB_ADDR, 0xFE, 0x00);
    if (band == NULL) {
        band = heap_caps_malloc(VIEW * BAND * sizeof(uint16_t), MALLOC_CAP_DMA);
    }
    cam_ready = band != NULL;
    return cam_ready;
}

/* Shared with the sentry and the web snapshot, which start the camera from
 * their own tasks. */
bool k10_cam_start(void)
{
    static SemaphoreHandle_t lock;
    static StaticSemaphore_t lock_buf;
    static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    taskENTER_CRITICAL(&mux);
    if (lock == NULL) {
        lock = xSemaphoreCreateMutexStatic(&lock_buf);
    }
    taskEXIT_CRITICAL(&mux);
    xSemaphoreTake(lock, portMAX_DELAY);
    bool ok = cam_init_locked();
    xSemaphoreGive(lock);
    return ok;
}

static bool cam_init(void) { return k10_cam_start(); }

/* The DMA line buffer for the screen, allocated with the camera at boot.
 * Shared with the vision app; only the main loop uses it. */
uint16_t *k10_cam_band(void) { return band; }
bool k10_cam_ready(void) { return cam_ready; }

/* Called at boot, before the speech models and Wi-Fi take their share of
 * internal RAM, so the camera's DMA buffers always fit. The camera then
 * stays on. */
void k10_cam_boot(void)
{
    quiet = true;
    k10_cam_start();
    quiet = false;
}

static void apply_flip(void)
{
    sensor_t *s = esp_camera_sensor_get();
    if (s != NULL) {
        s->set_vflip(s, flip);
        s->set_hmirror(s, flip);
    }
}

static void status(void)
{
    char line[64];
    snprintf(line, sizeof line, "%-10s %3lu.%lu fps", frozen ? "frozen" : "live",
             (unsigned long)(fps_x10 / 10), (unsigned long)(fps_x10 % 10));
    k10_lcd_text(8, STATUS_Y, line, GREEN, BLACK);
}

static void enter(void)
{
    k10_screen_claim(true);
    k10_lcd_fill(0, 0, K10_LCD_W, K10_LCD_H, BLACK);
    k10_lcd_text(8, STATUS_Y + 24, "A freeze  B flip", DIM, BLACK);
    k10_lcd_text(8, STATUS_Y + 44, "hold A: home", DIM, BLACK);
    if (!cam_init()) {
        k10_lcd_text(8, 100, "camera init failed", GREEN, BLACK);
        return;
    }
    frozen = false;
    frames = 0;
    fps_start = deck_port_millis();
    status();
}

static void tick(uint32_t now)
{
    if (!cam_ready || frozen) {
        return;
    }
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb == NULL) {
        return;
    }
    if (fb->width >= VIEW && fb->height >= VIEW) {
        const uint8_t *src = fb->buf;
        int x0 = (int)(fb->width - VIEW) / 2;
        for (int y = 0; y < VIEW; y += BAND) {
            for (int r = 0; r < BAND; r++) {
                const uint16_t *row = (const uint16_t *)(src + ((size_t)(y + r) * fb->width + x0) * 2);
                uint16_t *dst = band + r * VIEW;
                if (swap_bytes) {
                    for (int i = 0; i < VIEW; i++) {
                        dst[i] = (uint16_t)((row[i] >> 8) | (row[i] << 8));
                    }
                } else {
                    memcpy(dst, row, VIEW * 2);
                }
            }
            k10_lcd_blit(0, y, VIEW, BAND, band);
        }
    }
    esp_camera_fb_return(fb);
    frames++;
    if (now - fps_start >= 1000) {
        fps_x10 = frames * 10000u / (now - fps_start);
        frames = 0;
        fps_start = now;
        status();
    }
}

static void event(const deck_event_t *ev)
{
    if (ev->type != DECK_EV_BUTTON) {
        return;
    }
    if (ev->source == 0) {
        frozen = !frozen;
        status();
    } else if (ev->source == 1) {
        flip = !flip;
        apply_flip();
    }
}

static void exit_app(void)
{
    k10_screen_claim(false);
}

/* ------------------------------------------------------------- shell */

static void cmd_cam(int argc, char **argv)
{
    if (argc == 1) {
        deck_printf("camera %s%s, %lu.%lu fps, flip %s, swap %s\r\n",
                    cam_ready ? "ready" : "failed: ", cam_ready ? "" : cam_err,
                    (unsigned long)(fps_x10 / 10), (unsigned long)(fps_x10 % 10),
                    flip ? "on" : "off", swap_bytes ? "on" : "off");
    } else if (strcmp(argv[1], "flip") == 0) {
        flip = !flip;
        apply_flip();
    } else if (strcmp(argv[1], "mirror") == 0) {
        sensor_t *s = esp_camera_sensor_get();
        if (s != NULL) {
            s->set_hmirror(s, !s->status.hmirror);
        }
    } else if (strcmp(argv[1], "swap") == 0) {
        swap_bytes = !swap_bytes; /* if colours look wrong */
    } else if (strcmp(argv[1], "exposure") == 0 && argc == 3) {
        int v = atoi(argv[2]);
        k10_i2c_write_reg(K10_CAM_SCCB_ADDR, 0xFE, 0x01);
        k10_i2c_write_reg(K10_CAM_SCCB_ADDR, 0x13, (uint8_t)(v & 0xFF));
        k10_i2c_write_reg(K10_CAM_SCCB_ADDR, 0xFE, 0x00);
    } else {
        deck_puts("usage: cam [flip|mirror|swap|exposure <0-255>]\r\n");
    }
}

static const deck_cmd_t cam_cmds[] = {
    {"cam", "camera: cam [flip|mirror|swap|exposure n]", cmd_cam},
};

static int init(void)
{
    if (!cam_ready && cam_err[0] != '\0') {
        deck_printf("camera: failed at boot: %s\r\n", cam_err);
    }
    return deck_shell_register(cam_cmds, 1);
}

const deck_app_t camera_app = {
    .name = "camera",
    .summary = "live camera view",
    .init = init,
    .enter = enter,
    .tick = tick,
    .event = event,
    .exit = exit_app,
};

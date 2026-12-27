/* The K10's environment sensors, as telemetry for the whole deck.
 *
 *   AHT20      0x38  temperature, relative humidity
 *   LTR-303    0x29  ambient light (lux)
 *   SC7A20H    0x19  3-axis accelerometer: pose and motion
 *
 * A background task reads them every 2 s (the AHT20 and LTR-303 need
 * 80-120 ms per reading, too slow for the main loop). The readings appear
 * in the env app, the `env` command, the status page and the telemetry the
 * deck link sends to the linked board. Conversions follow the k10-lua
 * firmware (MIT). */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"

#include "deck.h"
#include "deck_link.h"
#include "deck_port.h"
#include "k10_board.h"

#define ADDR_AHT20 0x38
#define ADDR_LTR303 0x29
#define ADDR_SC7A20 0x19
#define PERIOD_MS 2000
#define MOTION_G 0.15f        /* change in g between readings that counts as moving */
#define MOTION_HOLD_MS 4000u

static SemaphoreHandle_t lock;
static k10_env_t env = {.pose = "?"};
static volatile bool motion_started; /* for the main loop: post an event */
static bool fahrenheit;

/* ------------------------------------------------------------- drivers */

static bool aht20_read(float *t_c, float *rh)
{
    static const uint8_t cmd[3] = {0xAC, 0x33, 0x00}; /* trigger a measurement */
    uint8_t d[7] = {0};
    if (k10_i2c_write(ADDR_AHT20, cmd, sizeof cmd) != ESP_OK) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(80));
    if (k10_i2c_read(ADDR_AHT20, d, sizeof d) != ESP_OK || (d[0] & 0x80) != 0) {
        return false; /* no answer, or still busy */
    }
    uint32_t raw_h = ((uint32_t)d[1] << 12) | ((uint32_t)d[2] << 4) | ((uint32_t)d[3] >> 4);
    uint32_t raw_t = (((uint32_t)d[3] & 0x0F) << 16) | ((uint32_t)d[4] << 8) | (uint32_t)d[5];
    *rh = (float)raw_h * 100.0f / 1048576.0f;
    *t_c = (float)raw_t * 200.0f / 1048576.0f - 50.0f;
    return true;
}

static bool ltr303_start(void)
{
    /* active mode, gain 1x; 100 ms integration, 200 ms repeat */
    return k10_i2c_write_reg(ADDR_LTR303, 0x80, 0x01) == ESP_OK && k10_i2c_write_reg(ADDR_LTR303, 0x85, 0x02) == ESP_OK;
}

static bool ltr303_read(float *lux)
{
    uint8_t d[4] = {0}; /* CH1 low/high, then CH0 low/high: must be read in this order */
    if (k10_i2c_read_regs(ADDR_LTR303, 0x88, d, sizeof d) != ESP_OK) {
        return false;
    }
    float c1 = (float)(d[0] | (d[1] << 8)), c0 = (float)(d[2] | (d[3] << 8));
    float sum = c0 + c1, ratio = sum > 0 ? c1 / sum : 0;
    float l = ratio < 0.45f   ? 1.7743f * c0 + 1.1059f * c1
              : ratio < 0.60f ? 4.2785f * c0 - 2.0360f * c1
              : ratio < 0.80f ? 0.5926f * c0 + 0.5794f * c1
                              : 0.0f;
    *lux = l < 0 ? 0 : l;
    return true;
}

static bool sc7a20_start(void)
{
    return k10_i2c_write_reg(ADDR_SC7A20, 0x20, 0x57) == ESP_OK; /* 100 Hz, x/y/z on */
}

static bool sc7a20_read(float *gx, float *gy, float *gz)
{
    uint8_t d[6] = {0};
    if (k10_i2c_read_regs(ADDR_SC7A20, 0x28 | 0x80, d, sizeof d) != ESP_OK) { /* 0x80: auto-increment */
        return false;
    }
    *gx = (float)((int16_t)((d[1] << 8) | d[0]) >> 4) / 1000.0f;
    *gy = (float)((int16_t)((d[3] << 8) | d[2]) >> 4) / 1000.0f;
    *gz = (float)((int16_t)((d[5] << 8) | d[4]) >> 4) / 1000.0f;
    return true;
}

static const char *pose_of(float x, float y, float z)
{
    float ax = fabsf(x), ay = fabsf(y), az = fabsf(z);
    if (az > ax && az > ay) {
        return z > 0 ? "flat" : "face down";
    }
    if (ay > ax) {
        return y > 0 ? "upright" : "upside down";
    }
    return "on its side";
}

/* ---------------------------------------------------------------- task */

static void sensor_task(void *arg)
{
    (void)arg;
    bool light_on = false, accel_on = false;
    float lx = 0, ly = 0, lz = 0;
    uint32_t moved_ms = 0;
    for (;;) {
        k10_env_t r = {.pose = "?"};
        if (!light_on) {
            light_on = ltr303_start();
        }
        if (!accel_on) {
            accel_on = sc7a20_start();
        }
        r.th_ok = aht20_read(&r.temp_c, &r.rh);
        r.light_ok = light_on && ltr303_read(&r.lux);
        r.accel_ok = accel_on && sc7a20_read(&r.gx, &r.gy, &r.gz);
        uint32_t now = deck_port_millis();
        if (r.accel_ok) {
            r.pose = pose_of(r.gx, r.gy, r.gz);
            float d = fabsf(r.gx - lx) + fabsf(r.gy - ly) + fabsf(r.gz - lz);
            if (d > MOTION_G && (lx != 0 || ly != 0 || lz != 0)) {
                if (now - moved_ms > MOTION_HOLD_MS) {
                    motion_started = true;
                }
                moved_ms = now;
            }
            lx = r.gx;
            ly = r.gy;
            lz = r.gz;
            r.moving = moved_ms != 0 && now - moved_ms < MOTION_HOLD_MS;
        }
        r.updated_ms = now;
        xSemaphoreTake(lock, portMAX_DELAY);
        env = r;
        xSemaphoreGive(lock);
        vTaskDelay(pdMS_TO_TICKS(PERIOD_MS));
    }
}

void k10_env_get(k10_env_t *out)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    *out = env;
    xSemaphoreGive(lock);
}

/* --------------------------------------------------------- telemetry */

static float show_temp(float c) { return fahrenheit ? c * 9.0f / 5.0f + 32.0f : c; }

static size_t telem_extra(char *buf, size_t len)
{
    k10_env_t e;
    k10_env_get(&e);
    size_t o = 0;
    if (e.th_ok) {
        o += (size_t)snprintf(buf + o, len - o, "temp=%.1f rh=%.0f ", e.temp_c, e.rh);
    }
    if (e.light_ok && o < len) {
        o += (size_t)snprintf(buf + o, len - o, "lux=%.0f ", e.lux);
    }
    if (e.accel_ok && o < len) {
        o += (size_t)snprintf(buf + o, len - o, "pose=%s moving=%d", strcmp(e.pose, "on its side") == 0 ? "side" :
                              strcmp(e.pose, "face down") == 0 ? "facedown" : strcmp(e.pose, "upside down") == 0 ? "upsidedown" : e.pose,
                              e.moving ? 1 : 0);
    }
    if (o < len) {
        o += k10_vision_telem(buf + o, len - o);
    }
    return o < len ? o : len - 1;
}

void k10_sensors_poll(void)
{
    if (motion_started) {
        motion_started = false;
        deck_event_post(DECK_EV_USER, DECK_SRC_MOTION, 1); /* the deck was picked up or moved */
    }
}

/* --------------------------------------------------------------- shell */

static void print_env(void)
{
    k10_env_t e;
    k10_env_get(&e);
    const char u = fahrenheit ? 'F' : 'C';
    if (e.th_ok) {
        deck_printf("temp     %.1f %c\r\nhumidity %.0f %%\r\n", show_temp(e.temp_c), u, e.rh);
    } else {
        deck_puts("temp/humidity: no reading\r\n");
    }
    if (e.light_ok) {
        deck_printf("light    %.0f lux\r\n", e.lux);
    } else {
        deck_puts("light: no reading\r\n");
    }
    if (e.accel_ok) {
        deck_printf("accel    %.2f %.2f %.2f g\r\npose     %s%s\r\n", e.gx, e.gy, e.gz, e.pose, e.moving ? ", moving" : "");
    } else {
        deck_puts("accel: no reading\r\n");
    }
}

static void cmd_env(int argc, char **argv)
{
    if (argc == 2 && (strcmp(argv[1], "c") == 0 || strcmp(argv[1], "f") == 0)) {
        fahrenheit = argv[1][0] == 'f';
    }
    print_env();
}

static const deck_cmd_t env_cmds[] = {
    {"env", "sensor readings: env [c|f]", cmd_env},
};

/* ----------------------------------------------------------- env app */

#define GREEN K10_RGB565(0, 255, 0)
#define DIM K10_RGB565(0, 120, 0)
#define AMBER K10_RGB565(255, 160, 0)
#define BLACK 0

static uint32_t drawn_ms;
static bool log_on;

static void draw(void)
{
    k10_env_t e;
    k10_env_get(&e);
    char s[32];
    if (e.th_ok) {
        snprintf(s, sizeof s, "%5.1f%c ", show_temp(e.temp_c), fahrenheit ? 'F' : 'C');
        k10_lcd_text_big(8, 44, s, GREEN, BLACK, 3);
        snprintf(s, sizeof s, "%3.0f%% RH ", e.rh);
        k10_lcd_text_big(8, 104, s, GREEN, BLACK, 2);
    } else {
        k10_lcd_text(8, 60, "temp/humidity: no data", AMBER, BLACK);
    }
    if (e.light_ok) {
        snprintf(s, sizeof s, "%5.0f lux  ", e.lux);
        k10_lcd_text_big(8, 148, s, GREEN, BLACK, 2);
    }
    if (e.accel_ok) {
        snprintf(s, sizeof s, "%-12s %-8s", e.pose, e.moving ? "MOVING" : "");
        k10_lcd_text(8, 196, s, e.moving ? AMBER : GREEN, BLACK);
        snprintf(s, sizeof s, "x%+.2f y%+.2f z%+.2f g", e.gx, e.gy, e.gz);
        k10_lcd_text(8, 216, s, DIM, BLACK);
    }
    char t[40];
    if (deck_time_format(t, sizeof t)) {
        t[19] = '\0'; /* date and time only */
        k10_lcd_text(8, 244, t, DIM, BLACK);
    }
    k10_lcd_text(8, 280, log_on ? "A log: on   B C/F" : "A log: off  B C/F", DIM, BLACK);
}

static void enter(void)
{
    k10_screen_claim(true);
    k10_lcd_fill(0, 0, K10_LCD_W, K10_LCD_H, BLACK);
    k10_lcd_text(8, 12, "-- env --", GREEN, BLACK);
    k10_lcd_text(8, 300, "hold A: home", DIM, BLACK);
    draw();
    drawn_ms = deck_port_millis();
}

static void tick(uint32_t now)
{
    if (now - drawn_ms >= 1000u) {
        drawn_ms = now;
        draw();
        if (log_on) {
            char t[100];
            telem_extra(t, sizeof t);
            deck_printf("env: %s\r\n", t); /* on the USB console and telnet, a CSV-ish log */
        }
    }
}

static void event(const deck_event_t *ev)
{
    if (ev->type == DECK_EV_BUTTON && ev->source == 0) {
        log_on = !log_on;
        draw();
    } else if (ev->type == DECK_EV_BUTTON && ev->source == 1) {
        fahrenheit = !fahrenheit;
        k10_lcd_fill(0, 40, K10_LCD_W, 100, BLACK);
        draw();
    }
}

static void exit_app(void) { k10_screen_claim(false); }

static int init(void)
{
    lock = xSemaphoreCreateMutex();
    xTaskCreatePinnedToCoreWithCaps(sensor_task, "deck_env", 3072, NULL, 3, NULL, 0, MALLOC_CAP_SPIRAM); /* never writes flash */
    deck_link_set_telem_extra(telem_extra);
    return deck_shell_register(env_cmds, 1);
}

const deck_app_t env_app = {
    .name = "env",
    .summary = "temp, light, motion",
    .init = init,
    .enter = enter,
    .tick = tick,
    .event = event,
    .exit = exit_app,
};

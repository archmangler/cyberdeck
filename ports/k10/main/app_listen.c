/* listen: voice step 1. Runs the K10's microphones (ES7243E over I2S),
 * shows a live sound meter, and turns loud sounds (a clap, a shout) into
 * DECK_EV_KEYWORD events: the same event that offline speech recognition
 * will send in step 2.
 *   A: reset counters   B: change trigger level   hold A: home
 * Shell: mic [threshold <dBFS>] */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "driver/i2s_std.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "deck.h"
#include "deck_port.h"
#include "k10_board.h"

#define RATE 24000
#define CHUNK 480 /* 20 ms of stereo frames */
#define GREEN K10_RGB565(0, 255, 0)
#define AMBER K10_RGB565(255, 160, 0)
#define DIM K10_RGB565(0, 120, 0)
#define BLACK 0
#define METER_X 8
#define METER_Y 120
#define METER_W 224
#define METER_H 40
#define FLOOR_DB (-70)

static i2s_chan_handle_t tx, rx;
static volatile int level_db10 = FLOOR_DB * 10; /* dBFS x10, written by the audio task */
static volatile int peak_db10 = FLOOR_DB * 10;
static int threshold_db = -20;
static uint32_t triggers, last_trigger_ms, last_draw_ms;
static bool mic_ok;

/* ES7243E init sequence: from the tested K10 board config used by the
 * k10-lua firmware (ESP-Claws). */
static esp_err_t es7243e_init(void)
{
    static const uint8_t seq[][2] = {
        {0x01, 0x3A}, {0x00, 0x80}, {0xF9, 0x00}, {0x04, 0x02}, {0x04, 0x01}, {0xF9, 0x01},
        {0x00, 0x1E}, {0x01, 0x00}, {0x02, 0x00}, {0x03, 0x20}, {0x04, 0x01}, {0x0D, 0x00},
        {0x05, 0x00}, {0x06, 0x03}, {0x07, 0x00}, {0x08, 0xFF}, {0x09, 0xCA}, {0x0A, 0x85},
        {0x0B, 0x00}, {0x0E, 0xBF}, {0x0F, 0x80}, {0x14, 0x0C}, {0x15, 0x0C}, {0x17, 0x02},
        {0x18, 0x26}, {0x19, 0x77}, {0x1A, 0xF4}, {0x1B, 0x66}, {0x1C, 0x44}, {0x1E, 0x00},
        {0x1F, 0x0C}, {0x20, 0x1A}, {0x21, 0x1A}, {0x00, 0x80}, {0x01, 0x3A}, {0x16, 0x3F},
        {0x16, 0x00}, {0xF9, 0x00}, {0x04, 0x01}, {0x17, 0x01}, {0x20, 0x10}, {0x21, 0x10},
        {0x00, 0x80}, {0x01, 0x3A}, {0x16, 0x3F}, {0x16, 0x00}, {0x20, 0x1A}, {0x21, 0x1A},
    };
    for (size_t i = 0; i < sizeof seq / sizeof seq[0]; i++) {
        esp_err_t err = k10_i2c_write_reg(K10_ES7243E_ADDR, seq[i][0], seq[i][1]);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

static void audio_task(void *arg)
{
    (void)arg;
    static int16_t buf[CHUNK * 2];
    int peak_hold = 0;
    for (;;) {
        size_t got = 0;
        if (i2s_channel_read(rx, buf, sizeof buf, &got, pdMS_TO_TICKS(100)) != ESP_OK || got == 0) {
            continue;
        }
        size_t n = got / sizeof(int16_t);
        double sum = 0;
        for (size_t i = 0; i < n; i += 2) { /* left slot = mic 1 */
            double v = buf[i];
            sum += v * v;
        }
        double rms = sqrt(sum / (double)(n / 2 ? n / 2 : 1));
        int db10 = rms < 1.0 ? FLOOR_DB * 10 : (int)(200.0 * log10(rms / 32768.0));
        if (db10 < FLOOR_DB * 10) {
            db10 = FLOOR_DB * 10;
        }
        level_db10 = db10;
        if (db10 > peak_db10 || ++peak_hold > 50) { /* hold the peak ~1 s */
            peak_db10 = db10;
            peak_hold = 0;
        }
    }
}

static bool mic_start(void)
{
    if (mic_ok) {
        return true;
    }
    if (es7243e_init() != ESP_OK) {
        deck_puts("mic: ES7243E not responding\r\n");
        return false;
    }
    i2s_chan_config_t ch = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    ch.dma_desc_num = 6;
    ch.dma_frame_num = 240;
    ch.auto_clear_after_cb = true; /* the speaker gets silence */
    if (i2s_new_channel(&ch, &tx, &rx) != ESP_OK) {
        return false;
    }
    i2s_std_config_t cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = K10_AUD_MCLK,
            .bclk = K10_AUD_BCLK,
            .ws = K10_AUD_WS,
            .dout = K10_AUD_DOUT,
            .din = K10_AUD_DIN,
        },
    };
    cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    if (i2s_channel_init_std_mode(tx, &cfg) != ESP_OK || i2s_channel_init_std_mode(rx, &cfg) != ESP_OK ||
        i2s_channel_enable(tx) != ESP_OK || i2s_channel_enable(rx) != ESP_OK) {
        deck_puts("mic: I2S setup failed\r\n");
        return false;
    }
    xTaskCreatePinnedToCore(audio_task, "deck_audio", 4096, NULL, 5, NULL, 1);
    mic_ok = true;
    return true;
}

static int db_to_x(int db10)
{
    int x = (db10 - FLOOR_DB * 10) * METER_W / (-FLOOR_DB * 10);
    return x < 0 ? 0 : (x > METER_W ? METER_W : x);
}

static void draw_static(void)
{
    k10_lcd_fill(0, 0, K10_LCD_W, K10_LCD_H, BLACK);
    k10_lcd_text(8, 16, "-- listen --", GREEN, BLACK);
    k10_lcd_text(8, 40, "voice step 1: sound", DIM, BLACK);
    k10_lcd_text(8, 56, "meter + clap trigger", DIM, BLACK);
    k10_lcd_text(8, 276, "A reset  B trigger lvl", DIM, BLACK);
    k10_lcd_text(8, 296, "hold A: home", DIM, BLACK);
}

static void draw_dynamic(void)
{
    int lv = level_db10, pk = peak_db10;
    int x = db_to_x(lv), xp = db_to_x(pk), xt = db_to_x(threshold_db * 10);
    k10_lcd_fill(METER_X, METER_Y, x, METER_H, lv >= threshold_db * 10 ? AMBER : GREEN);
    k10_lcd_fill(METER_X + x, METER_Y, METER_W - x, METER_H, K10_RGB565(0, 30, 0));
    k10_lcd_fill(METER_X + xp, METER_Y, 2, METER_H, GREEN);       /* peak marker */
    k10_lcd_fill(METER_X + xt, METER_Y - 8, 2, METER_H + 16, AMBER); /* trigger level */
    char line[64];
    snprintf(line, sizeof line, "level %4d dB  peak %4d", lv / 10, pk / 10);
    k10_lcd_text(8, 176, line, GREEN, BLACK);
    snprintf(line, sizeof line, "trigger %4d dB  hits %lu", threshold_db, (unsigned long)triggers);
    k10_lcd_text(8, 200, line, AMBER, BLACK);
}

static void enter(void)
{
    k10_screen_claim(true);
    draw_static();
    if (!mic_start()) {
        k10_lcd_text(8, 120, "mic init failed", AMBER, BLACK);
    }
}

static void tick(uint32_t now)
{
    if (!mic_ok) {
        return;
    }
    if (level_db10 >= threshold_db * 10 && now - last_trigger_ms > 400) {
        last_trigger_ms = now;
        triggers++;
        deck_event_post(DECK_EV_KEYWORD, 2 /* source: mic */, 1 /* "loud sound" */);
    }
    if (now - last_trigger_ms > 150) {
        for (unsigned i = 0; i < 3; i++) {
            deck_port_led_set(i, false); /* end of the trigger flash */
        }
    }
    if (now - last_draw_ms >= 80) {
        last_draw_ms = now;
        draw_dynamic();
    }
}

static void event(const deck_event_t *ev)
{
    if (ev->type == DECK_EV_KEYWORD) {
        /* flash the RGB LEDs on a trigger: in step 2 this is "keyword heard" */
        for (unsigned i = 0; i < 3; i++) {
            deck_port_led_set(i, true);
        }
        deck_printf("listen: trigger %lu\r\n", (unsigned long)triggers);
    } else if (ev->type == DECK_EV_BUTTON && ev->source == 0) {
        triggers = 0;
        peak_db10 = FLOOR_DB * 10;
    } else if (ev->type == DECK_EV_BUTTON && ev->source == 1) {
        threshold_db = threshold_db <= -50 ? -10 : threshold_db - 10; /* -10, -20 ... -50 */
    }
}

static void exit_app(void)
{
    for (unsigned i = 0; i < 3; i++) {
        deck_port_led_set(i, false);
    }
    k10_screen_claim(false);
}

static void cmd_mic(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "threshold") == 0) {
        threshold_db = atoi(argv[2]);
    }
    if (!mic_ok) {
        deck_puts("mic not started (run listen)\r\n");
        return;
    }
    deck_printf("mic level %d dBFS, peak %d, trigger %d, hits %lu\r\n", level_db10 / 10, peak_db10 / 10,
                threshold_db, (unsigned long)triggers);
}

static const deck_cmd_t mic_cmds[] = {
    {"mic", "microphone level: mic [threshold <dB>]", cmd_mic},
};

static int init(void) { return deck_shell_register(mic_cmds, 1); }

const deck_app_t listen_app = {
    .name = "listen",
    .summary = "mic meter + clap",
    .init = init,
    .enter = enter,
    .tick = tick,
    .event = event,
    .exit = exit_app,
};

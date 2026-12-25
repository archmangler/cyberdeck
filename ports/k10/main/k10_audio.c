/* The K10's microphones as a shared service: one I2S stream at 16 kHz that
 * the sound meter (listen) and the speech recogniser (voice) both read.
 *
 * ES7243E ADC at 0x11 on the shared I2C bus, I2S0 full duplex (the NS4168
 * amp's enable shares the WS line, so TX runs too, sending silence). */
#include <math.h>

#include "driver/i2s_std.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "deck.h"
#include "k10_board.h"

#define FRAMES 320 /* 20 ms at 16 kHz */
#define FLOOR_DB10 (-700)

static i2s_chan_handle_t tx, rx;
static volatile int level_db10 = FLOOR_DB10;
static volatile k10_audio_sink_t sink;
static bool started;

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
    static int16_t buf[FRAMES * 2]; /* interleaved stereo: L = mic, R = second ADC channel */
    for (;;) {
        size_t got = 0;
        if (i2s_channel_read(rx, buf, sizeof buf, &got, pdMS_TO_TICKS(100)) != ESP_OK || got == 0) {
            continue;
        }
        size_t frames = got / (2 * sizeof(int16_t));
        double sum = 0;
        for (size_t i = 0; i < frames; i++) {
            double v = buf[2 * i];
            sum += v * v;
        }
        double rms = sqrt(sum / (double)(frames ? frames : 1));
        int db10 = rms < 1.0 ? FLOOR_DB10 : (int)(200.0 * log10(rms / 32768.0));
        level_db10 = db10 < FLOOR_DB10 ? FLOOR_DB10 : db10;
        k10_audio_sink_t fn = sink;
        if (fn != NULL) {
            fn(buf, frames);
        }
    }
}

bool k10_audio_start(void)
{
    if (started) {
        return true;
    }
    if (es7243e_init() != ESP_OK) {
        deck_puts("audio: ES7243E not responding\r\n");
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
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(K10_AUDIO_RATE),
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
        deck_puts("audio: I2S setup failed\r\n");
        return false;
    }
    xTaskCreatePinnedToCore(audio_task, "deck_audio", 4096, NULL, 6, NULL, 1);
    started = true;
    return true;
}

int k10_audio_level_db10(void) { return level_db10; }

void k10_audio_set_sink(k10_audio_sink_t fn) { sink = fn; }

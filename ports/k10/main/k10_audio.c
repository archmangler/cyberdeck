/* The K10's microphones as a shared service: one I2S stream at 16 kHz that
 * the sound meter (listen) and the speech recogniser (voice) both read.
 *
 * ES7243E ADC at 0x11 on the shared I2C bus, I2S0 full duplex (the NS4168
 * amp's enable shares the WS line, so TX runs too, sending silence). */
#include <math.h>
#include <string.h>

#include "driver/i2s_std.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "deck.h"
#include "k10_board.h"

#define FRAMES 320 /* 20 ms at 16 kHz */
#define FLOOR_DB10 (-700)

static i2s_chan_handle_t tx, rx;
static volatile int level_db10 = FLOOR_DB10;
static volatile k10_audio_sink_t sink;
static bool started;
static QueueHandle_t tones; /* uint16_t: a tone, a speech clip or a pause */
static volatile bool playing;
static int volume = 7;       /* speech, 0-10 */
#define TOK_CLIP 0x100u
#define TOK_PAUSE 0x200u      /* + tens of milliseconds */

/* Speech clips (tools/make_voice.py): 16 kHz mu-law, embedded in the app. */
#include "voice/clips.h"
extern const uint8_t clips_start[] asm("_binary_clips_bin_start");
static int16_t ulaw[256];

static void ulaw_table(void)
{
    for (int i = 0; i < 256; i++) {
        int u = ~i & 0xFF, t = ((u & 0x0F) << 3) + 0x84;
        t <<= (u & 0x70) >> 4;
        ulaw[i] = (int16_t)((u & 0x80) ? (0x84 - t) : (t - 0x84));
    }
}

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

/* ------------------------------------------------------ feedback tones */

typedef struct {
    uint16_t hz, ms; /* hz 0 = silence */
} tone_step_t;

static const tone_step_t tone_wake[] = {{880, 70}, {0, 0}};
static const tone_step_t tone_ok[] = {{1320, 60}, {0, 30}, {1760, 90}, {0, 0}};
static const tone_step_t tone_fail[] = {{440, 140}, {0, 30}, {330, 200}, {0, 0}};
static const tone_step_t tone_sent[] = {{1320, 40}, {0, 0}};

static void write_mono(int16_t *buf, int n)
{
    for (int i = n - 1; i >= 0; i--) { /* expand in place to stereo */
        buf[2 * i] = buf[2 * i + 1] = buf[i];
    }
    size_t written;
    i2s_channel_write(tx, buf, (size_t)n * 4, &written, pdMS_TO_TICKS(100));
}

static void play_clip(unsigned id, int16_t *buf)
{
    if (id >= K10_SAY_COUNT) {
        return;
    }
    const uint8_t *src = clips_start + k10_clips[id].offset;
    uint32_t left = k10_clips[id].len;
    int vol = volume;
    while (left > 0) {
        int n = left > 160 ? 160 : (int)left;
        for (int i = 0; i < n; i++) {
            buf[i] = (int16_t)(ulaw[src[i]] * vol / 10);
        }
        write_mono(buf, n);
        src += n;
        left -= (uint32_t)n;
    }
}

static void play_tone(k10_tone_t t, int16_t *buf, float *phase)
{
    const tone_step_t *seq = t == K10_TONE_WAKE ? tone_wake
                             : t == K10_TONE_OK ? tone_ok
                             : t == K10_TONE_SENT ? tone_sent
                                                  : tone_fail;
    for (; seq->ms != 0; seq++) {
        float step = 2.0f * (float)M_PI * seq->hz / K10_AUDIO_RATE;
        for (int chunk = 0; chunk < seq->ms / 10; chunk++) {
            for (int i = 0; i < 160; i++) {
                /* 5 ms fade in/out on each step: no clicks */
                int pos = chunk * 160 + i, total = seq->ms * 16;
                float env = pos < 80 ? pos / 80.0f : (total - pos < 80 ? (total - pos) / 80.0f : 1.0f);
                buf[i] = seq->hz ? (int16_t)(6000.0f * env * sinf(*phase)) : 0;
                *phase += step;
                if (*phase > 2.0f * (float)M_PI) {
                    *phase -= 2.0f * (float)M_PI;
                }
            }
            write_mono(buf, 160);
        }
    }
}

static void tone_task(void *arg)
{
    (void)arg;
    static int16_t buf[160 * 2]; /* 10 ms stereo */
    float phase = 0;
    for (;;) {
        uint16_t tok;
        if (xQueueReceive(tones, &tok, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        playing = true;
        if (tok >= TOK_PAUSE) {
            memset(buf, 0, sizeof buf);
            for (unsigned i = 0; i < tok - TOK_PAUSE; i++) {
                write_mono(buf, 160);
            }
        } else if (tok >= TOK_CLIP) {
            play_clip(tok - TOK_CLIP, buf);
        } else {
            play_tone((k10_tone_t)tok, buf, &phase);
        }
        if (uxQueueMessagesWaiting(tones) == 0) {
            memset(buf, 0, sizeof buf); /* let the speaker's echo die down before listening again */
            for (int i = 0; i < 15; i++) {
                write_mono(buf, 160);
            }
            playing = uxQueueMessagesWaiting(tones) != 0;
        }
    }
}

void k10_audio_tone(k10_tone_t tone)
{
    uint16_t tok = (uint16_t)tone;
    if (tones != NULL) {
        xQueueSend(tones, &tok, 0);
    }
}

void k10_say(unsigned clip)
{
    uint16_t tok = (uint16_t)(TOK_CLIP + clip);
    if (tones != NULL && clip < K10_SAY_COUNT) {
        xQueueSend(tones, &tok, pdMS_TO_TICKS(20));
    }
}

void k10_say_pause(unsigned ms)
{
    uint16_t tok = (uint16_t)(TOK_PAUSE + (ms / 10 > 255 ? 255 : ms / 10));
    if (tones != NULL) {
        xQueueSend(tones, &tok, pdMS_TO_TICKS(20));
    }
}

void k10_say_stop(void)
{
    if (tones != NULL) {
        xQueueReset(tones);
    }
}

bool k10_audio_speaking(void) { return playing || (tones != NULL && uxQueueMessagesWaiting(tones) != 0); }

void k10_say_volume(int v) { volume = v < 0 ? 0 : v > 10 ? 10 : v; }
int k10_say_get_volume(void) { return volume; }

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
    ulaw_table();
    tones = xQueueCreate(256, sizeof(uint16_t));
    xTaskCreatePinnedToCore(tone_task, "deck_tone", 3072, NULL, 4, NULL, 0);
    started = true;
    return true;
}

int k10_audio_level_db10(void) { return level_db10; }

void k10_audio_set_sink(k10_audio_sink_t fn) { sink = fn; }

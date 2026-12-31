/* UNIHIKER K10 board map (ESP32-S3-WROOM-1 N16R8).
 * Sources: the open k10-lua firmware (github.com/rockets-cn/k10-lua) and
 * Black Electronics' ESP-IDF write-up, both from DFRobot's V1.0 schematic. */
#ifndef K10_BOARD_H
#define K10_BOARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_camera.h"
#include "esp_err.h"

/* I2C bus: XL9535 IO expander, sensors, camera control */
#define K10_I2C_SDA 47
#define K10_I2C_SCL 48
#define K10_I2C_HZ 400000

/* XL9535 (PCA9555-compatible) at 0x20.
 *   P00 LCD backlight (out), P01 camera reset (out), P02 key B (in, active low)
 *   P14 key A (in, active low), P17 user LED (out) */
#define K10_EXP_ADDR 0x20
#define K10_EXP_BIT_LCD_BL 0
#define K10_EXP_BIT_CAM_RST 1
#define K10_EXP_BIT_KEY_B 2
#define K10_EXP_BIT_KEY_A 12
#define K10_EXP_BIT_USER_LED 15

/* ILI9341 LCD, 240x320, write-only SPI */
#define K10_LCD_MOSI 21
#define K10_LCD_SCLK 12
#define K10_LCD_CS 14
#define K10_LCD_DC 13
#define K10_LCD_W 240
#define K10_LCD_H 320

/* 3x WS2812 RGB LEDs */
#define K10_RGB_GPIO 46
#define K10_RGB_COUNT 3

/* Camera: GC2145 on the DVP bus, SCCB shares the I2C bus above (port 0) */
#define K10_CAM_XCLK 7
#define K10_CAM_PCLK 17
#define K10_CAM_VSYNC 4
#define K10_CAM_HREF 5
#define K10_CAM_D0 8
#define K10_CAM_D1 10
#define K10_CAM_D2 11
#define K10_CAM_D3 9
#define K10_CAM_D4 18
#define K10_CAM_D5 16
#define K10_CAM_D6 15
#define K10_CAM_D7 6
#define K10_CAM_SCCB_ADDR 0x3C

/* Audio: I2S0, ES7243E ADC (mics) at 0x11, NS4168 amp. The amp's enable
 * shares the WS line, so the bus runs full duplex. */
#define K10_AUD_MCLK 3
#define K10_AUD_BCLK 0
#define K10_AUD_WS 38
#define K10_AUD_DOUT 45
#define K10_AUD_DIN 39
#define K10_ES7243E_ADDR 0x11
#define K10_AUDIO_RATE 16000 /* what the speech models expect */

/* k10_audio.c: shared microphone stream. The sink runs on the audio task
 * with interleaved stereo frames (left = microphone). */
typedef void (*k10_audio_sink_t)(const int16_t *stereo, size_t frames);
bool k10_audio_start(void);
int k10_audio_level_db10(void); /* dBFS x10 of the last 20 ms */
void k10_audio_set_sink(k10_audio_sink_t fn);
typedef enum { K10_TONE_WAKE, K10_TONE_OK, K10_TONE_FAIL, K10_TONE_SENT } k10_tone_t;
void k10_audio_tone(k10_tone_t tone); /* short beeps on the speaker, never blocks */
/* Speech: clips from voice/clips.h (K10_SAY_...), queued after any tones. */
void k10_say(unsigned clip);
void k10_say_pause(unsigned ms);
void k10_say_warning(void); /* a low beep and "Warning." */
void k10_say_stop(void);
bool k10_audio_speaking(void); /* the microphone path ignores this time */
void k10_say_volume(int v);   /* 0-10 */
int k10_say_get_volume(void);
void k10_report(void);        /* k10_speech.c: "Computer, report" */
void k10_node_report(void); /* the linked H573I-DK */
bool k10_node_linked(void);
void k10_speech_init(void);

/* k10_link.c: deck link over TCP 7777 and UART1 on the edge connector */
void k10_link_init(void);
void k10_link_poll(void);
void k10_link_set_tcp(bool on); /* also used by voice: "open link" / "terminate link" */
bool k10_wifi_connected(void);  /* app_wifi.c */
bool k10_wifi_ip(char *buf, size_t len);
void k10_net_tools_init(void); /* k10_net_tools.c: net, ping, traceroute, nslookup */
void k10_telnet_off(void);      /* app_wifi.c */
bool k10_telnet_active(void);   /* someone is logged in over the network */
bool k10_wifi_running(void);    /* radio on, connected or not */

/* k10_sensors.c: AHT20 temperature/humidity, LTR-303 light, SC7A20H accelerometer */
typedef struct {
    bool th_ok, light_ok, accel_ok;
    float temp_c, rh, lux, gx, gy, gz;
    bool moving;          /* moved in the last few seconds */
    const char *pose;     /* "flat", "face down", "upright", "upside down", "on its side" */
    uint32_t updated_ms;
} k10_env_t;
void k10_env_get(k10_env_t *out);
void k10_sensors_poll(void);

/* app_camera.c / k10_sentry.c: shared camera, security/wildlife camera */
bool k10_cam_start(void); /* safe from any task */
void k10_cam_boot(void);
uint16_t *k10_cam_band(void);
bool k10_cam_ready(void); /* 240x16 DMA screen buffer, main loop only */  /* app_main, before anything else takes internal RAM */
void k10_sentry_poll(void);
void k10_sentry_web(void *httpd); /* adds the gallery to the web server */
void k10_sentry_set(bool armed);
void k10_sentry_snap(void);
bool k10_sentry_armed(void);
uint32_t k10_sentry_total(void);
uint32_t k10_sentry_kept(void);
uint32_t k10_sentry_slots(void);

/* k10_vision.cpp / app_vision.c: on-device detection (ESP-DL) */
typedef struct {
    int x0, y0, x1, y1; /* box in frame pixels */
    float score;
} k10_det_t;
void k10_vision_init(void);
bool k10_vision_select(const char *name); /* person, face, cat, dog, off (saved) */
const char *k10_vision_model(void);
const char *k10_vision_next(void);
int k10_vision_detect(const camera_fb_t *fb, k10_det_t *out, int max, uint32_t *ms); /* any task; -1 = off */
void k10_vision_draw_box(uint8_t *img, int w, int h, const k10_det_t *d, uint16_t color);
void k10_vision_poll(void);
size_t k10_vision_telem(char *buf, size_t len);
const char *k10_vision_seen(void);
int k10_vision_seen_count(void); /* -1 = not looked yet */

/* k10_gateway.c: internet time, status web page, deck password */
void k10_gateway_init(void);
void k10_gateway_poll(void);
bool k10_pw_exists(void);
bool k10_pw_check(const char *pw);

/* k10_voice.c: speech recogniser, drained from the main loop */
void k10_voice_poll(void);

/* app_wifi.c: the telnet side of the console */
void k10_net_poll(void);
int k10_net_getc(void);
void k10_net_write(const char *s, size_t len);

/* k10_io.c */
esp_err_t k10_i2c_write_reg(uint8_t addr, uint8_t reg, uint8_t val);
esp_err_t k10_i2c_write(uint8_t addr, const uint8_t *data, size_t len);
esp_err_t k10_i2c_read(uint8_t addr, uint8_t *data, size_t len);
esp_err_t k10_i2c_read_regs(uint8_t addr, uint8_t reg, uint8_t *data, size_t len);
bool k10_io_init(void);
bool k10_io_sleep(void); /* instead of k10_io_init(): everything off, keys readable */

/* k10_power.c */
bool k10_power_boot(void); /* first thing in app_main; does not return if we are to sleep. True: just woken */
void k10_power_init(void);
bool k10_keys_read(bool *a_down, bool *b_down); /* false on I2C error */
void k10_backlight(bool on);
void k10_user_led(bool on);
void k10_rgb_set(unsigned index, uint8_t r, uint8_t g, uint8_t b);
void k10_rgb_show(void);

/* k10_screen.c: a text terminal mirroring the console */
bool k10_screen_init(void);
void k10_screen_write(const char *s, unsigned len);
void k10_screen_refresh(void); /* push changed rows; call from the main loop */
/* An app can take the whole screen (camera, meters). While claimed the
 * terminal keeps its text but does not draw; releasing redraws it. */
void k10_screen_claim(bool claimed);
bool k10_screen_claimed(void);
/* Draw RGB565 pixels (already byte-swapped for the panel). Blocks until sent. */
void k10_lcd_blit(int x, int y, int w, int h, const uint16_t *px);
void k10_lcd_fill(int x, int y, int w, int h, uint16_t rgb565);
void k10_lcd_text(int x, int y, const char *s, uint16_t fg, uint16_t bg); /* 8x16 cells */
void k10_lcd_text_big(int x, int y, const char *s, uint16_t fg, uint16_t bg, int scale); /* (8s)x(16s) */
#define K10_RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

#endif /* K10_BOARD_H */

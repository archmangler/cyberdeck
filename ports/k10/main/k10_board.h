/* UNIHIKER K10 board map (ESP32-S3-WROOM-1 N16R8).
 * Sources: the open k10-lua firmware (github.com/rockets-cn/k10-lua) and
 * Black Electronics' ESP-IDF write-up, both from DFRobot's V1.0 schematic. */
#ifndef K10_BOARD_H
#define K10_BOARD_H

#include <stdbool.h>
#include <stdint.h>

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

/* k10_io.c */
bool k10_io_init(void);
bool k10_keys_read(bool *a_down, bool *b_down); /* false on I2C error */
void k10_backlight(bool on);
void k10_user_led(bool on);
void k10_rgb_set(unsigned index, uint8_t r, uint8_t g, uint8_t b);
void k10_rgb_show(void);

/* k10_screen.c: a text terminal mirroring the console */
bool k10_screen_init(void);
void k10_screen_write(const char *s, unsigned len);
void k10_screen_refresh(void); /* push changed rows; call from the main loop */

#endif /* K10_BOARD_H */

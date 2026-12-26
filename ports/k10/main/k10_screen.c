/* A green-on-black text terminal on the K10's ILI9341, mirroring the DeckOS
 * console. 240x320 portrait, 8x8 font drawn 8x16 (doubled rows):
 * 30 columns x 20 rows. Only changed rows are pushed, at most every 40 ms. */
#include <string.h>

#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_st7789.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "font8x8_basic.h"
#include "k10_board.h"

#define COLS (K10_LCD_W / 8)
#define ROWS (K10_LCD_H / 16)
#define FG 0x07E0 /* green, RGB565 */
#define BG 0x0000
#define REFRESH_US 40000

static const char *TAG = "k10_screen";
static esp_lcd_panel_handle_t panel;
static char grid[ROWS][COLS];
static bool dirty[ROWS];
static int cur_x, cur_y;
static uint16_t *rowbuf; /* one text row of pixels, DMA-capable */
static int64_t last_refresh;
static SemaphoreHandle_t xfer_done;

static bool on_color_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *ev, void *ctx)
{
    (void)io;
    (void)ev;
    (void)ctx;
    BaseType_t woke = pdFALSE;
    xSemaphoreGiveFromISR(xfer_done, &woke);
    return woke == pdTRUE;
}

static uint16_t swap16(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); } /* SPI sends MSB first */

bool k10_screen_init(void)
{
    spi_bus_config_t bus = {
        .mosi_io_num = K10_LCD_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = K10_LCD_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = K10_LCD_W * 16 * 2 + 64,
    };
    if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
        ESP_LOGE(TAG, "spi bus init failed");
        return false;
    }
    esp_lcd_panel_io_handle_t io;
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num = K10_LCD_DC,
        .cs_gpio_num = K10_LCD_CS,
        .pclk_hz = 40 * 1000 * 1000,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 4,
        .on_color_trans_done = on_color_done,
    };
    xfer_done = xSemaphoreCreateBinary();
    if (esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_cfg, &io) != ESP_OK) {
        return false;
    }
    /* The ST7789 driver's command set (SLPOUT, MADCTL, COLMOD, CASET, RASET,
     * RAMWR, DISPON) is the same as the ILI9341's, so no extra component is
     * needed. Swap for espressif/esp_lcd_ili9341 if colours or gamma look off. */
    esp_lcd_panel_dev_config_t pcfg = {
        .reset_gpio_num = -1,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    if (esp_lcd_new_panel_st7789(io, &pcfg, &panel) != ESP_OK) {
        return false;
    }
    esp_lcd_panel_reset(panel);
    esp_lcd_panel_init(panel);
    esp_lcd_panel_invert_color(panel, false);
    /* The K10's panel is mounted flipped: mirror Y gives upright 240x320
     * (the same default as the k10-lua firmware's rotation mode 1). */
    esp_lcd_panel_mirror(panel, false, true);
    esp_lcd_panel_disp_on_off(panel, true);

    rowbuf = heap_caps_malloc(K10_LCD_W * 16 * sizeof(uint16_t), MALLOC_CAP_DMA);
    if (rowbuf == NULL) {
        panel = NULL;
        return false;
    }
    memset(grid, ' ', sizeof grid);
    for (int r = 0; r < ROWS; r++) {
        dirty[r] = true;
    }
    k10_screen_refresh();
    return true;
}

static void scroll(void)
{
    memmove(grid[0], grid[1], (ROWS - 1) * COLS);
    memset(grid[ROWS - 1], ' ', COLS);
    for (int r = 0; r < ROWS; r++) {
        dirty[r] = true;
    }
    cur_y = ROWS - 1;
}

static void newline(void)
{
    cur_x = 0;
    if (++cur_y >= ROWS) {
        scroll();
    }
}

/* The row is full: move the word being typed to the next row, unless the
 * row has no space to break at or the break falls right at the end. */
static void wrap(bool at_space)
{
    char carry[COLS];
    int n = 0;
    if (!at_space) {
        int sp = COLS - 1;
        while (sp >= 0 && grid[cur_y][sp] != ' ') {
            sp--;
        }
        if (sp > 0) {
            n = COLS - 1 - sp;
            memcpy(carry, &grid[cur_y][sp + 1], (size_t)n);
            memset(&grid[cur_y][sp + 1], ' ', (size_t)n);
            dirty[cur_y] = true;
        }
    }
    newline();
    memcpy(grid[cur_y], carry, (size_t)n);
    cur_x = n;
    dirty[cur_y] = true;
}

void k10_screen_write(const char *s, unsigned len)
{
    if (panel == NULL) {
        return;
    }
    for (unsigned i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\n') {
            newline();
        } else if (c == '\r') {
            cur_x = 0;
        } else if (c == '\b') {
            if (cur_x > 0) {
                cur_x--;
            }
        } else if (c >= 0x20 && c < 0x7f) {
            if (cur_x >= COLS) {
                wrap(c == ' ');
                if (c == ' ') {
                    continue; /* a space at the wrap point is dropped */
                }
            }
            grid[cur_y][cur_x++] = (char)c;
            dirty[cur_y] = true;
        }
    }
}

static void draw_row(int r)
{
    const uint16_t fg = swap16(FG), bg = swap16(BG);
    for (int py = 0; py < 16; py++) {
        uint16_t *line = rowbuf + py * K10_LCD_W;
        for (int col = 0; col < COLS; col++) {
            unsigned char bits = font8x8_basic[(unsigned char)grid[r][col] & 0x7f][py / 2];
            for (int px = 0; px < 8; px++) {
                line[col * 8 + px] = (bits >> px) & 1u ? fg : bg; /* bit 0 = leftmost */
            }
        }
    }
    /* draw_bitmap only queues the DMA transfer: wait for it before rowbuf
     * is reused, or the panel shows half-drawn rows. */
    esp_lcd_panel_draw_bitmap(panel, 0, r * 16, K10_LCD_W, r * 16 + 16, rowbuf);
    xSemaphoreTake(xfer_done, pdMS_TO_TICKS(100));
}

static bool claimed;

void k10_screen_claim(bool on)
{
    claimed = on;
    if (!on) {
        for (int r = 0; r < ROWS; r++) {
            dirty[r] = true;
        }
        last_refresh = 0;
    }
}

bool k10_screen_claimed(void) { return claimed; }

void k10_lcd_blit(int x, int y, int w, int h, const uint16_t *px)
{
    if (panel == NULL || w <= 0 || h <= 0) {
        return;
    }
    esp_lcd_panel_draw_bitmap(panel, x, y, x + w, y + h, px);
    xSemaphoreTake(xfer_done, pdMS_TO_TICKS(200));
}

void k10_lcd_fill(int x, int y, int w, int h, uint16_t color)
{
    if (panel == NULL) {
        return;
    }
    const uint16_t c = swap16(color);
    for (int i = 0; i < K10_LCD_W * 16; i++) {
        rowbuf[i] = c;
    }
    while (h > 0) { /* in bands that fit rowbuf */
        int band = h < 16 ? h : 16;
        int rows_px = (w * band <= K10_LCD_W * 16) ? band : (K10_LCD_W * 16) / w;
        k10_lcd_blit(x, y, w, rows_px, rowbuf);
        y += rows_px;
        h -= rows_px;
    }
}

void k10_lcd_text(int x, int y, const char *str, uint16_t fg_rgb, uint16_t bg_rgb)
{
    if (panel == NULL) {
        return;
    }
    const uint16_t fg = swap16(fg_rgb), bg = swap16(bg_rgb);
    int n = (int)strlen(str);
    if (x + n * 8 > K10_LCD_W) {
        n = (K10_LCD_W - x) / 8;
    }
    if (n <= 0) {
        return;
    }
    for (int py = 0; py < 16; py++) {
        for (int i = 0; i < n; i++) {
            unsigned char bits = font8x8_basic[(unsigned char)str[i] & 0x7f][py / 2];
            for (int px = 0; px < 8; px++) {
                rowbuf[py * n * 8 + i * 8 + px] = (bits >> px) & 1u ? fg : bg;
            }
        }
    }
    k10_lcd_blit(x, y, n * 8, 16, rowbuf);
}

void k10_lcd_text_big(int x, int y, const char *str, uint16_t fg_rgb, uint16_t bg_rgb, int scale)
{
    if (panel == NULL || scale < 1 || scale > 3) {
        return;
    }
    const uint16_t fg = swap16(fg_rgb), bg = swap16(bg_rgb);
    const int cw = 8 * scale, ch = 16 * scale; /* one character fits rowbuf (24x48 at most) */
    for (; *str != '\0' && x + cw <= K10_LCD_W; str++, x += cw) {
        const unsigned char *glyph = (const unsigned char *)font8x8_basic[(unsigned char)*str & 0x7f];
        for (int py = 0; py < ch; py++) {
            unsigned char bits = glyph[py / (2 * scale)];
            for (int px = 0; px < cw; px++) {
                rowbuf[py * cw + px] = (bits >> (px / scale)) & 1u ? fg : bg;
            }
        }
        k10_lcd_blit(x, y, cw, ch, rowbuf);
    }
}

void k10_screen_refresh(void)
{
    if (panel == NULL || claimed) {
        return;
    }
    int64_t now = esp_timer_get_time();
    if (now - last_refresh < REFRESH_US) {
        return;
    }
    last_refresh = now;
    for (int r = 0; r < ROWS; r++) {
        if (dirty[r]) {
            dirty[r] = false;
            draw_row(r);
        }
    }
}

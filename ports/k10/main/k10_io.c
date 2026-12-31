/* K10 I/O: the XL9535 expander (keys, backlight, user LED) and the WS2812s. */
#include "driver/i2c_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "k10_board.h"

static const char *TAG = "k10_io";

/* ------------------------------------------------------------ expander */

#define EXP_INPUT0 0x00
#define EXP_OUTPUT0 0x02
#define EXP_OUTPUT1 0x03
#define EXP_CONFIG0 0x06
#define EXP_CONFIG1 0x07

static i2c_master_bus_handle_t bus;
static i2c_master_dev_handle_t exp_dev;
static uint8_t out0 = 0x00, out1 = 0x00; /* shadow of the output registers */

static esp_err_t exp_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(exp_dev, buf, sizeof buf, 50);
}

/* ------------------------------------------------------------- WS2812 */

static rmt_channel_handle_t rmt_chan;
static rmt_encoder_handle_t rmt_enc;
static uint8_t grb[K10_RGB_COUNT * 3];

static bool rgb_init(void)
{
    rmt_tx_channel_config_t ch = {
        .gpio_num = K10_RGB_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000, /* 0.1 us per tick */
        .mem_block_symbols = 64,
        .trans_queue_depth = 2,
    };
    if (rmt_new_tx_channel(&ch, &rmt_chan) != ESP_OK) {
        return false;
    }
    rmt_bytes_encoder_config_t enc = {
        .bit0 = {.level0 = 1, .duration0 = 3, .level1 = 0, .duration1 = 9}, /* 0.3 / 0.9 us */
        .bit1 = {.level0 = 1, .duration0 = 9, .level1 = 0, .duration1 = 3}, /* 0.9 / 0.3 us */
        .flags.msb_first = 1,
    };
    if (rmt_new_bytes_encoder(&enc, &rmt_enc) != ESP_OK) {
        return false;
    }
    return rmt_enable(rmt_chan) == ESP_OK;
}

void k10_rgb_set(unsigned i, uint8_t r, uint8_t g, uint8_t b)
{
    if (i < K10_RGB_COUNT) {
        grb[i * 3 + 0] = g;
        grb[i * 3 + 1] = r;
        grb[i * 3 + 2] = b;
    }
}

void k10_rgb_show(void)
{
    if (rmt_chan == NULL) {
        return;
    }
    rmt_transmit_config_t tx = {.loop_count = 0};
    rmt_transmit(rmt_chan, rmt_enc, grb, sizeof grb, &tx);
    rmt_tx_wait_all_done(rmt_chan, 20);
    /* the next frame starts after >50 us of low level: callers are slower */
}

/* --------------------------------------------------------------- init */

static bool exp_init(void)
{
    i2c_master_bus_config_t bcfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = K10_I2C_SDA,
        .scl_io_num = K10_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    if (i2c_new_master_bus(&bcfg, &bus) != ESP_OK) {
        ESP_LOGE(TAG, "i2c bus init failed");
        return false;
    }
    i2c_device_config_t dcfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = K10_EXP_ADDR,
        .scl_speed_hz = K10_I2C_HZ,
    };
    if (i2c_master_bus_add_device(bus, &dcfg, &exp_dev) != ESP_OK) {
        return false;
    }
    /* Port 0: P00, P01 outputs. Port 1: P17 output. Everything else input. */
    return exp_write(EXP_CONFIG0, 0xFC) == ESP_OK && exp_write(EXP_CONFIG1, 0x7F) == ESP_OK;
}

/* For the power-down sleep: screen dark, camera in reset, LEDs off. */
bool k10_io_sleep(void)
{
    bool ok = exp_init() && exp_write(EXP_OUTPUT0, 0) == ESP_OK && exp_write(EXP_OUTPUT1, 0) == ESP_OK;
    if (rgb_init()) {
        k10_rgb_show();
        rmt_disable(rmt_chan); /* it would keep the chip from sleeping deeply */
    }
    return ok;
}

bool k10_io_init(void)
{
    bool ok = exp_init();
    /* Power-up sequence used by the factory firmware: backlight and camera
     * reset low for 100 ms, then high. */
    out0 = 0x00;
    ok = ok && exp_write(EXP_OUTPUT0, out0) == ESP_OK && exp_write(EXP_OUTPUT1, out1) == ESP_OK;
    vTaskDelay(pdMS_TO_TICKS(100));
    out0 = (1u << K10_EXP_BIT_LCD_BL) | (1u << K10_EXP_BIT_CAM_RST);
    ok = ok && exp_write(EXP_OUTPUT0, out0) == ESP_OK;
    if (!ok) {
        ESP_LOGE(TAG, "XL9535 expander not responding at 0x%02x", K10_EXP_ADDR);
    }
    if (!rgb_init()) {
        ESP_LOGE(TAG, "WS2812 init failed");
    }
    k10_rgb_show(); /* all off */
    return ok;
}

/* Any device on the shared bus; each is added on first use. The camera's
 * driver, the mic codec, the sensor task and the main loop all come here,
 * so the device list is guarded. (The bus itself is locked by the driver.) */
static i2c_master_dev_handle_t get_dev(uint8_t addr)
{
    static struct {
        uint8_t addr;
        i2c_master_dev_handle_t dev;
    } devs[8];
    static int ndev;
    static SemaphoreHandle_t lock;
    if (lock == NULL) {
        lock = xSemaphoreCreateMutex(); /* first call is from app_main, before other tasks */
    }
    i2c_master_dev_handle_t dev = NULL;
    xSemaphoreTake(lock, portMAX_DELAY);
    for (int i = 0; i < ndev; i++) {
        if (devs[i].addr == addr) {
            dev = devs[i].dev;
        }
    }
    if (dev == NULL && ndev < (int)(sizeof devs / sizeof devs[0])) {
        i2c_device_config_t cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = addr,
            .scl_speed_hz = 100000,
        };
        if (i2c_master_bus_add_device(bus, &cfg, &dev) == ESP_OK) {
            devs[ndev].addr = addr;
            devs[ndev].dev = dev;
            ndev++;
        } else {
            dev = NULL;
        }
    }
    xSemaphoreGive(lock);
    return dev;
}

esp_err_t k10_i2c_write_reg(uint8_t addr, uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    return k10_i2c_write(addr, buf, sizeof buf);
}

esp_err_t k10_i2c_write(uint8_t addr, const uint8_t *data, size_t len)
{
    i2c_master_dev_handle_t dev = get_dev(addr);
    return dev == NULL ? ESP_ERR_NOT_FOUND : i2c_master_transmit(dev, data, len, 50);
}

esp_err_t k10_i2c_read(uint8_t addr, uint8_t *data, size_t len)
{
    i2c_master_dev_handle_t dev = get_dev(addr);
    return dev == NULL ? ESP_ERR_NOT_FOUND : i2c_master_receive(dev, data, len, 50);
}

esp_err_t k10_i2c_read_regs(uint8_t addr, uint8_t reg, uint8_t *data, size_t len)
{
    i2c_master_dev_handle_t dev = get_dev(addr);
    return dev == NULL ? ESP_ERR_NOT_FOUND : i2c_master_transmit_receive(dev, &reg, 1, data, len, 50);
}

bool k10_keys_read(bool *a_down, bool *b_down)
{
    uint8_t reg = EXP_INPUT0, in[2];
    if (i2c_master_transmit_receive(exp_dev, &reg, 1, in, 2, 20) != ESP_OK) {
        return false;
    }
    uint16_t bits = (uint16_t)in[0] | ((uint16_t)in[1] << 8);
    *a_down = (bits & (1u << K10_EXP_BIT_KEY_A)) == 0; /* active low */
    *b_down = (bits & (1u << K10_EXP_BIT_KEY_B)) == 0;
    return true;
}

void k10_backlight(bool on)
{
    out0 = on ? (out0 | (1u << K10_EXP_BIT_LCD_BL)) : (out0 & ~(1u << K10_EXP_BIT_LCD_BL));
    exp_write(EXP_OUTPUT0, out0);
}

void k10_user_led(bool on)
{
    uint8_t bit = 1u << (K10_EXP_BIT_USER_LED - 8);
    out1 = on ? (out1 | bit) : (out1 & ~bit);
    exp_write(EXP_OUTPUT1, out1);
}

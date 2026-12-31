/* DeckOS port for the DFRobot UNIHIKER K10 (ESP32-S3).
 *   console  native USB Serial/JTAG (the K10's USB-C port), mirrored on the LCD
 *   LEDs     led0..2 = the three WS2812s (cyan, amber, magenta), led3 = user LED
 *   buttons  A = button 0 (long press: home), B = button 1
 *   network  telnet on port 23 joins the console when turned on (app_wifi.c)
 *   timing   esp_timer */
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "esp_private/esp_clk.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "deck.h"
#include "deck_port.h"
#include "deck_power.h"
#include "k10_board.h"

#define DEBOUNCE_MS 20u
#define LONG_PRESS_MS 600u
#define KEY_POLL_MS 10u
#define LED_COUNT (K10_RGB_COUNT + 1u)

static const uint8_t led_rgb[K10_RGB_COUNT][3] = {{0, 40, 40}, {48, 24, 0}, {40, 0, 40}};
static bool led_on[LED_COUNT];
static bool usb_ok;

/* ------------------------------------------------------ board info */

const char *deck_port_board_name(void) { return "UNIHIKER K10"; }
uint32_t deck_port_cpu_hz(void) { return (uint32_t)esp_clk_cpu_freq(); }
uint32_t deck_port_millis(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
uint32_t deck_port_micros(void) { return (uint32_t)esp_timer_get_time(); }

/* --------------------------------------------------------- console */

void deck_port_write(const char *s, size_t len)
{
    if (usb_ok) {
        usb_serial_jtag_write_bytes(s, len, 0); /* never block if no host is listening */
    }
    k10_net_write(s, len);
    k10_screen_write(s, (unsigned)len);
}

int deck_port_getc(void)
{
    uint8_t c;
    if (usb_ok && usb_serial_jtag_read_bytes(&c, 1, 0) == 1) {
        return c;
    }
    return k10_net_getc();
}

/* ------------------------------------------------------------- LEDs */

unsigned deck_port_led_count(void) { return LED_COUNT; }

void deck_port_led_set(unsigned i, bool on)
{
    if (i >= LED_COUNT || led_on[i] == on) {
        return;
    }
    led_on[i] = on;
    if (i < K10_RGB_COUNT) {
        const uint8_t *c = led_rgb[i];
        k10_rgb_set(i, on ? c[0] : 0, on ? c[1] : 0, on ? c[2] : 0);
        k10_rgb_show();
    } else {
        k10_user_led(on);
    }
}

bool deck_port_led_get(unsigned i) { return i < LED_COUNT && led_on[i]; }

/* ---------------------------------------------------------- buttons */

typedef struct {
    bool stable, last_raw, long_sent;
    uint32_t changed_ms, pressed_ms;
} k10_key_t;

static void key_update(k10_key_t *k, bool raw, uint16_t source, uint32_t now)
{
    if (raw != k->last_raw) {
        k->last_raw = raw;
        k->changed_ms = now;
    }
    if (raw != k->stable && now - k->changed_ms >= DEBOUNCE_MS) {
        k->stable = raw;
        if (raw) {
            k->pressed_ms = now;
            k->long_sent = false;
        } else if (!k->long_sent) {
            deck_event_post(DECK_EV_BUTTON, source, 0);
        }
    }
    if (k->stable && !k->long_sent && now - k->pressed_ms >= LONG_PRESS_MS) {
        k->long_sent = true;
        deck_event_post(DECK_EV_BUTTON_LONG, source, 0);
    }
}

void deck_port_poll(void)
{
    static k10_key_t key_a, key_b;
    static uint32_t last_poll;
    uint32_t now = deck_port_millis();

    k10_screen_refresh();
    k10_net_poll();
    k10_voice_poll();
    deck_power_tick();
    k10_link_poll();
    k10_gateway_poll();
    k10_sensors_poll();
    k10_sentry_poll();
    k10_vision_poll();

    if (now - last_poll < KEY_POLL_MS) {
        return; /* keys sit behind I2C: poll at 100 Hz, not every loop */
    }
    last_poll = now;
    bool a, b;
    if (k10_keys_read(&a, &b)) {
        key_update(&key_a, a, 0, now);
        key_update(&key_b, b, 1, now);
    }
}

/* ------------------------------------------------------------ power */

void deck_port_idle(void)
{
    vTaskDelay(1); /* 1 ms at CONFIG_FREERTOS_HZ=1000; lets the idle task run */
}

void deck_port_reboot(void)
{
    vTaskDelay(pdMS_TO_TICKS(20));
    esp_restart();
}

/* ------------------------------------------------------------- main */

void app_main(void)
{
    bool woke = k10_power_boot();
    usb_serial_jtag_driver_config_t ucfg = {.rx_buffer_size = 256, .tx_buffer_size = 1024};
    usb_ok = usb_serial_jtag_driver_install(&ucfg) == ESP_OK;

    /* settings (Wi-Fi network, telnet, voice) live in NVS */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    k10_io_init();
    k10_screen_init();
    k10_cam_boot(); /* first, while internal DMA RAM is plentiful */

    k10_link_init();
    deck_init();
    k10_power_init();
    if (woke) {
        deck_log(DECK_LOG_INFO, "SYS", "woken by a button");
    }
    for (;;) {
        deck_step();
    }
}

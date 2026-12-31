/* Power down. Everything is ended by a restart; the new start sees the mark
 * and goes to sleep before anything else is switched on. The keys sit behind
 * the I2C expander and cannot wake the chip, so it looks at them twice a
 * second. That is light sleep: a deep sleep would have to boot each time.
 *
 * USB is unplugged while asleep. Reset also wakes the board. */
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "soc/usb_serial_jtag_struct.h"

#include "deck.h"
#include "deck_port.h"
#include "deck_power.h"
#include "k10_board.h"

#define SLEEP 0x534C4550u
#define WOKE 0x574F4B45u
#define LOOK_US 500000u

static RTC_NOINIT_ATTR uint32_t mark; /* survives a restart, means nothing after a power-up */

/* Unplug from the computer, or plug in again. Without this it does not notice
 * the sleep, and the port stays dead after waking until the cable is pulled. */
static void usb_plugged(bool on)
{
    USB_SERIAL_JTAG.conf0.dp_pullup = on;
    USB_SERIAL_JTAG.conf0.pad_pull_override = !on;
}

static bool key_held(void)
{
    bool a = false, b = false;
    return k10_keys_read(&a, &b) && (a || b);
}

bool k10_power_boot(void)
{
    uint32_t m = esp_reset_reason() == ESP_RST_SW ? mark : 0;
    mark = 0;
    if (m != SLEEP) {
        return m == WOKE;
    }
    bool a, b;
    if (!k10_io_sleep() || !k10_keys_read(&a, &b)) {
        esp_restart(); /* no keys, no way to wake up: start normally */
    }
    while (key_held()) { /* let go first */
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    usb_plugged(false);
    esp_sleep_enable_timer_wakeup(LOOK_US);
    for (;;) {
        esp_light_sleep_start();
        if (key_held()) {
            vTaskDelay(pdMS_TO_TICKS(40));
            if (key_held()) {
                usb_plugged(true);
                mark = WOKE;
                esp_restart();
            }
        }
        vTaskDelay(1);
    }
}

static void sleep_now(void)
{
    mark = SLEEP;
    deck_port_reboot();
}

static void done(bool ok, const char *msg)
{
    (void)msg;
    k10_audio_tone(ok ? K10_TONE_OK : K10_TONE_FAIL);
}

void k10_power_init(void)
{
    static const deck_power_t p = {
        .sleep = sleep_now, .done = done, .wake_hint = "powering down. Hold A or B for a second to wake."};
    deck_power_init(&p);
}

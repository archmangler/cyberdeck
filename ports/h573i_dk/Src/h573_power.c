/* Power down: Stop mode, everything off but the blue USER button (PC13).
 * Stop rather than Standby: the pins keep their levels, so the screen's
 * backlight stays off. The button restarts the board. The board's power LEDs
 * and the ST-LINK stay on; no software can switch those off. */
#include "main.h"

#include "deck.h"
#include "deck_listen.h"
#include "deck_port.h"
#include "deck_power.h"
#include "h573_power.h"
#include "stm32h573i_discovery_lcd.h"

#define WOKE 0x574F4B45u /* left in a backup register across the restart */

static void backup_on(void)
{
    __HAL_RCC_RTC_CLK_ENABLE();
    HAL_PWR_EnableBkUpAccess();
}

bool h573_power_woke(void)
{
    backup_on();
    bool woke = TAMP->BKP0R == WOKE;
    TAMP->BKP0R = 0;
    return woke;
}

static bool pressed(void) { return HAL_GPIO_ReadPin(GPIOC, GPIO_PIN_13) == GPIO_PIN_SET; }

static void sleep_now(void)
{
    deck_listen_off();
    for (unsigned i = 0; i < deck_port_led_count(); i++) {
        deck_port_led_set(i, false);
    }
    BSP_LCD_DisplayOff(0);
    HAL_GPIO_WritePin(LCD_BL_CTRL_GPIO_PORT, LCD_BL_CTRL_PIN, GPIO_PIN_RESET);

    /* From here on no interrupt runs; a pending one still ends the sleep, so
     * leave only the button's. */
    __disable_irq();
    HAL_SuspendTick();
    SCB->ICSR = SCB_ICSR_PENDSTCLR_Msk;
    for (unsigned i = 0; i < sizeof NVIC->ICER / sizeof NVIC->ICER[0]; i++) {
        NVIC->ICER[i] = 0xFFFFFFFFu;
        NVIC->ICPR[i] = 0xFFFFFFFFu;
    }
    GPIO_InitTypeDef g = {.Pin = GPIO_PIN_13, .Mode = GPIO_MODE_IT_RISING, .Pull = GPIO_PULLDOWN};
    HAL_GPIO_Init(GPIOC, &g);
    NVIC_EnableIRQ(EXTI13_IRQn);

    for (;;) {
        __HAL_GPIO_EXTI_CLEAR_IT(GPIO_PIN_13);
        NVIC_ClearPendingIRQ(EXTI13_IRQn);
        HAL_PWR_EnterSTOPMode(PWR_LOWPOWERREGULATOR_ON, PWR_STOPENTRY_WFI);
        bool held = true; /* a press, not a glitch: about 50 ms on the wake-up clock */
        for (volatile uint32_t i = 0; i < 100000u && held; i++) {
            held = pressed();
        }
        if (held) {
            backup_on();
            TAMP->BKP0R = WOKE;
            NVIC_SystemReset();
        }
    }
}

void h573_power_init(void)
{
    static const deck_power_t p = {
        .sleep = sleep_now, .wake_hint = "powering down. Press the blue button to wake.", .obey_peer = true};
    deck_power_init(&p);
}

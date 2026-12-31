/* DeckOS firmware entry point for the STM32H573I-DK.
 * Clock setup is taken from ST's GPIO_IOToggle example for this board:
 * 25 MHz HSE (bypass) -> PLL1 -> 250 MHz SYSCLK, voltage scale 0. */
#include "main.h"

#include "deck.h"
#include "h573_eth.h"

static void SystemClock_Config(void);
static void ICache_Init(void);

int main(void)
{
    HAL_Init();
    SystemClock_Config();
    h573_eth_read_id(); /* before the cache: the ID area cannot be read through it */
    ICache_Init();
    deck_port_init();

    deck_init();
    for (;;) {
        deck_step();
    }
}

static void SystemClock_Config(void)
{
    RCC_OscInitTypeDef osc = {0};
    RCC_ClkInitTypeDef clk = {0};

    __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE0);
    while (!__HAL_PWR_GET_FLAG(PWR_FLAG_VOSRDY)) {
    }

    osc.OscillatorType = RCC_OSCILLATORTYPE_HSE;
    osc.HSEState = RCC_HSE_BYPASS_DIGITAL;
    osc.PLL.PLLState = RCC_PLL_ON;
    osc.PLL.PLLSource = RCC_PLL1_SOURCE_HSE;
    osc.PLL.PLLM = 5;
    osc.PLL.PLLN = 100;
    osc.PLL.PLLP = 2;
    osc.PLL.PLLQ = 2;
    osc.PLL.PLLR = 2;
    osc.PLL.PLLRGE = RCC_PLL1_VCIRANGE_2;
    osc.PLL.PLLVCOSEL = RCC_PLL1_VCORANGE_WIDE;
    osc.PLL.PLLFRACN = 0;
    if (HAL_RCC_OscConfig(&osc) != HAL_OK) {
        Error_Handler();
    }

    clk.ClockType = RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_SYSCLK | RCC_CLOCKTYPE_PCLK1 |
                    RCC_CLOCKTYPE_PCLK2 | RCC_CLOCKTYPE_PCLK3;
    clk.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
    clk.AHBCLKDivider = RCC_SYSCLK_DIV1;
    clk.APB1CLKDivider = RCC_HCLK_DIV1;
    clk.APB2CLKDivider = RCC_HCLK_DIV1;
    clk.APB3CLKDivider = RCC_HCLK_DIV1;
    if (HAL_RCC_ClockConfig(&clk, FLASH_LATENCY_5) != HAL_OK) {
        Error_Handler();
    }
}

static void ICache_Init(void)
{
    if (HAL_ICACHE_Enable() != HAL_OK) {
        Error_Handler();
    }
}

/* Fatal error: blink the red LED fast forever. */
void Error_Handler(void)
{
    __disable_irq();
    BSP_LED_Init(LED3);
    for (;;) {
        BSP_LED_Toggle(LED3);
        for (volatile uint32_t i = 0; i < 2000000u; i++) {
        }
    }
}

#ifdef USE_FULL_ASSERT
void assert_failed(uint8_t *file, uint32_t line)
{
    (void)file;
    (void)line;
    Error_Handler();
}
#endif

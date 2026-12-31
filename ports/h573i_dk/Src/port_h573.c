/* DeckOS port for the STM32H573I-DK (MB1677).
 *   console  USART1 (PA9/PA10) -> ST-LINK virtual COM port, 115200 8N1
 *   LEDs     LD1 green, LD2 orange, LD3 red, LD4 blue (via the ST BSP)
 *   screen   240x240 LCD: operations log or console mirror (h573_screen.c)
 *   link     USART3 on the Arduino header, D0/D1 (h573_link.c)
 *   network  Ethernet jack, CN8 (h573_eth.c, net/deck_net.c)
 *   mic      off until `listen` turns it on; LD4 blue is lit while it runs
 *   button   B2 "USER" (PC13), active high; short and long press events
 *   timing   SysTick 1 ms (HAL), DWT cycle counter for microseconds */
#include "main.h"

#include "deck.h"
#include "deck_port.h"
#include "deck_listen.h"
#include "deck_net.h"
#include "deck_power.h"
#include "h573_eth.h"
#include "h573_link.h"
#include "h573_mic.h"
#include "h573_power.h"
#include "h573_screen.h"

#define RX_BUF_LEN 128u            /* power of two */
#define DEBOUNCE_MS 20u
#define LONG_PRESS_MS 600u

static volatile uint8_t rx_buf[RX_BUF_LEN];
static volatile uint32_t rx_head, rx_tail;
static uint8_t rx_byte;

static const Led_TypeDef led_map[] = {LED1, LED2, LED3, LED4};
#define MIC_LED 3u /* LD4, blue: always on while the microphone runs */
#define LED_N (sizeof led_map / sizeof led_map[0])

/* ------------------------------------------------------------- init */

static void log_reset_reason(void)
{
    bool woke = h573_power_woke();
    /* Every reset also pulls the reset pin low, so test that flag last. */
    if (__HAL_RCC_GET_FLAG(RCC_FLAG_IWDGRST) || __HAL_RCC_GET_FLAG(RCC_FLAG_WWDGRST)) {
        deck_log(DECK_LOG_WARN, "SYS", "reset by watchdog");
    } else if (__HAL_RCC_GET_FLAG(RCC_FLAG_LPWRRST)) {
        deck_log(DECK_LOG_WARN, "SYS", "reset by low-power fault");
    } else if (woke) {
        deck_log(DECK_LOG_INFO, "SYS", "woken by the blue button");
    } else if (__HAL_RCC_GET_FLAG(RCC_FLAG_SFTRST)) {
        deck_log(DECK_LOG_INFO, "SYS", "reset by software");
    } else if (__HAL_RCC_GET_FLAG(RCC_FLAG_BORRST)) {
        deck_log(DECK_LOG_INFO, "SYS", "power on");
    } else {
        deck_log(DECK_LOG_INFO, "SYS", "reset pin");
    }
    __HAL_RCC_CLEAR_RESET_FLAGS();
}

void deck_port_init(void)
{
    for (unsigned i = 0; i < LED_N; i++) {
        BSP_LED_Init(led_map[i]);
        BSP_LED_Off(led_map[i]);
    }
    BSP_PB_Init(BUTTON_USER, BUTTON_MODE_GPIO);

    COM_InitTypeDef com = {
        .BaudRate = 115200,
        .WordLength = COM_WORDLENGTH_8B,
        .StopBits = COM_STOPBITS_1,
        .Parity = COM_PARITY_NONE,
        .HwFlowCtl = COM_HWCONTROL_NONE,
    };
    if (BSP_COM_Init(COM1, &com) != BSP_ERROR_NONE) {
        Error_Handler();
    }
    HAL_NVIC_SetPriority(USART1_IRQn, 5, 0);
    HAL_NVIC_EnableIRQ(USART1_IRQn);
    HAL_UART_Receive_IT(&hcom_uart[COM1], &rx_byte, 1);

    /* Cycle counter for deck_port_micros() */
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

    log_reset_reason();
    h573_screen_init();
    h573_link_init();
    h573_eth_init();
    h573_mic_init();
    h573_power_init();
}

/* --------------------------------------------------------- console */

void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart)
{
    if (huart == &hcom_uart[COM1]) {
        if (rx_head - rx_tail < RX_BUF_LEN) {
            rx_buf[rx_head & (RX_BUF_LEN - 1u)] = rx_byte;
            rx_head++;
        }
        HAL_UART_Receive_IT(huart, &rx_byte, 1);
    }
}

void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
{
    if (huart == &hcom_uart[COM1]) { /* overrun or framing: drop and re-arm */
        HAL_UART_Receive_IT(huart, &rx_byte, 1);
    }
}

void USART1_IRQHandler(void)
{
    HAL_UART_IRQHandler(&hcom_uart[COM1]);
}

void deck_port_write(const char *s, size_t len)
{
    HAL_UART_Transmit(&hcom_uart[COM1], (const uint8_t *)s, (uint16_t)len, 100);
    h573_screen_write(s, len);
}

int deck_port_getc(void)
{
    if (rx_tail == rx_head) {
        return -1;
    }
    int c = rx_buf[rx_tail & (RX_BUF_LEN - 1u)];
    rx_tail++;
    return c;
}

/* ------------------------------------------------------ board info */

const char *deck_port_board_name(void) { return "STM32H573I-DK"; }
uint32_t deck_port_cpu_hz(void) { return SystemCoreClock; }
uint32_t deck_port_millis(void) { return HAL_GetTick(); }
uint32_t deck_port_micros(void) { return DWT->CYCCNT / (SystemCoreClock / 1000000u); }

/* ------------------------------------------------------------- LEDs */

unsigned deck_port_led_count(void) { return LED_N; }

void deck_port_led_set(unsigned i, bool on)
{
    static bool blue; /* what LD4 was last told, for when the microphone is off */
    if (i == MIC_LED) {
        blue = on;
    } else if (i < LED_N) {
        if (on) {
            BSP_LED_On(led_map[i]);
        } else {
            BSP_LED_Off(led_map[i]);
        }
    }
    if (blue || h573_mic_live()) {
        BSP_LED_On(led_map[MIC_LED]);
    } else {
        BSP_LED_Off(led_map[MIC_LED]);
    }
}

bool deck_port_led_get(unsigned i)
{
    return i < LED_N && BSP_LED_GetState(led_map[i]) == 1;
}

/* ----------------------------------------------------------- button */

void deck_port_poll(void)
{
    h573_link_poll();
    deck_net_tick();
    deck_listen_tick();
    deck_power_tick();
    h573_screen_poll();

    static bool stable, last_raw;
    static uint32_t changed_ms, pressed_ms;
    static bool long_sent;

    uint32_t now = HAL_GetTick();
    bool raw = BSP_PB_GetState(BUTTON_USER) == 1; /* active high */

    if (raw != last_raw) {
        last_raw = raw;
        changed_ms = now;
    }
    if (raw != stable && now - changed_ms >= DEBOUNCE_MS) {
        stable = raw;
        if (stable) {
            pressed_ms = now;
            long_sent = false;
        } else if (!long_sent) {
            deck_event_post(DECK_EV_BUTTON, 0, 0);
        }
    }
    if (stable && !long_sent && now - pressed_ms >= LONG_PRESS_MS) {
        long_sent = true; /* fire while still held, so it feels instant */
        deck_event_post(DECK_EV_BUTTON_LONG, 0, 0);
    }
}

/* ------------------------------------------------------------ power */

void deck_port_idle(void)
{
    __WFI(); /* SysTick or the UART wakes us within 1 ms */
}

void deck_port_reboot(void)
{
    HAL_Delay(20); /* let the last characters leave the UART */
    NVIC_SystemReset();
}

/* ------------------------------------------- newlib stubs (no files) */

#include <errno.h>
#include <sys/stat.h>

int _close(int fd) { (void)fd; errno = EBADF; return -1; }
int _lseek(int fd, int off, int whence) { (void)fd; (void)off; (void)whence; return 0; }
int _read(int fd, char *p, int n) { (void)fd; (void)p; (void)n; return 0; }
int _write(int fd, const char *p, int n)
{
    (void)fd;
    deck_port_write(p, (size_t)n); /* printf() goes to the console too */
    return n;
}

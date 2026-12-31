/* Deck link transport: USART3 on the Arduino header, 115200 8N1, 3.3 V logic.
 *
 *   D1 (CN15 pin 2) = PB10 = TX  -> the peer's RX (K10: P1)
 *   D0 (CN15 pin 1) = PB11 = RX  <- the peer's TX (K10: P0)
 *   GND (CN13 pin 7)             -- the peer's GND
 *
 * STMod+ and Pmod also carry a UART, but by default their solder bridges
 * select SPI. Both directions run from the interrupt through byte rings, so a
 * long frame does not hold up the main loop. */
#include <stdio.h>
#include <string.h>

#include "main.h"

#include "deck.h"
#include "deck_link.h"
#include "deck_ring.h"
#include "h573_link.h"
#include "h573_mic.h"

#define BAUD 115200u

static volatile uint8_t rx_mem[2048], tx_mem[1024];
static deck_ring_t rx = {rx_mem, sizeof rx_mem, 0, 0};
static deck_ring_t tx = {tx_mem, sizeof tx_mem, 0, 0};
static volatile uint32_t line_errors, rx_lost;
static UART_HandleTypeDef uart;
static enum { MODE_OFF, MODE_ON, MODE_LOOP } mode;

void USART3_IRQHandler(void)
{
    uint32_t isr = USART3->ISR;
    if (isr & (USART_ISR_ORE | USART_ISR_FE | USART_ISR_NE)) {
        USART3->ICR = USART_ICR_ORECF | USART_ICR_FECF | USART_ICR_NECF;
        line_errors++; /* damaged frames fail their CRC and are dropped */
    }
    if (isr & USART_ISR_RXNE_RXFNE) {
        if (!deck_ring_put(&rx, (uint8_t)USART3->RDR)) {
            rx_lost++;
        }
    }
    if ((USART3->CR1 & USART_CR1_TXEIE_TXFNFIE) && (isr & USART_ISR_TXE_TXFNF)) {
        int b = deck_ring_get(&tx);
        if (b >= 0) {
            USART3->TDR = (uint8_t)b;
        } else {
            CLEAR_BIT(USART3->CR1, USART_CR1_TXEIE_TXFNFIE);
        }
    }
}

/* CR1 is also changed by the interrupt, so set the bit with it masked. */
static void tx_kick(void)
{
    NVIC_DisableIRQ(USART3_IRQn);
    __DSB();
    __ISB();
    SET_BIT(USART3->CR1, USART_CR1_TXEIE_TXFNFIE);
    NVIC_EnableIRQ(USART3_IRQn);
}

static void link_write(const uint8_t *d, size_t n, void *ctx)
{
    (void)ctx;
    uint32_t t0 = HAL_GetTick();
    while (n > 0) {
        if (deck_ring_put(&tx, *d)) {
            d++;
            n--;
            continue;
        }
        tx_kick(); /* full: let some out */
        if (HAL_GetTick() - t0 > 200u) {
            break; /* cannot happen at 115200 baud unless the UART is stuck */
        }
    }
    tx_kick();
}

/* loop: the UART hears its own transmitter (half-duplex mode joins them inside
 * the chip), so the board links to itself with nothing connected. */
static bool start(bool loop)
{
    GPIO_InitTypeDef io = {
        .Pin = GPIO_PIN_10 | GPIO_PIN_11,
        .Mode = GPIO_MODE_AF_PP,
        .Pull = GPIO_PULLUP, /* an unconnected RX idles high, not on noise */
        .Speed = GPIO_SPEED_FREQ_LOW,
        .Alternate = GPIO_AF7_USART3,
    };
    __HAL_RCC_USART3_CLK_ENABLE();
    __HAL_RCC_GPIOB_CLK_ENABLE();
    HAL_GPIO_Init(GPIOB, &io);

    memset(&uart, 0, sizeof uart);
    uart.Instance = USART3;
    uart.Init.BaudRate = BAUD;
    uart.Init.WordLength = UART_WORDLENGTH_8B;
    uart.Init.StopBits = UART_STOPBITS_1;
    uart.Init.Parity = UART_PARITY_NONE;
    uart.Init.Mode = UART_MODE_TX_RX;
    uart.Init.HwFlowCtl = UART_HWCONTROL_NONE;
    uart.Init.OverSampling = UART_OVERSAMPLING_16;
    if ((loop ? HAL_HalfDuplex_Init(&uart) : HAL_UART_Init(&uart)) != HAL_OK) {
        return false;
    }
    rx.head = rx.tail = tx.head = tx.tail = 0;
    SET_BIT(USART3->CR1, USART_CR1_RXNEIE_RXFNEIE);
    HAL_NVIC_SetPriority(USART3_IRQn, 6, 0);
    HAL_NVIC_EnableIRQ(USART3_IRQn);
    return true;
}

static void set_mode(int want)
{
    if (mode != MODE_OFF) {
        deck_link_detach();
        HAL_NVIC_DisableIRQ(USART3_IRQn);
        __HAL_RCC_USART3_FORCE_RESET();
        __HAL_RCC_USART3_RELEASE_RESET();
        HAL_GPIO_DeInit(GPIOB, GPIO_PIN_10 | GPIO_PIN_11);
        mode = MODE_OFF;
    }
    if (want == MODE_OFF) {
        return;
    }
    if (!start(want == MODE_LOOP)) {
        deck_log(DECK_LOG_ERROR, "LINK", "USART3 failed to start");
        return;
    }
    mode = want;
    deck_link_set_self_test(want == MODE_LOOP);
    deck_link_attach(link_write, NULL, want == MODE_LOOP ? "uart self-test" : "uart");
}

void h573_link_poll(void)
{
    uint8_t buf[64];
    size_t n = 0;
    int b;
    while (n < sizeof buf && (b = deck_ring_get(&rx)) >= 0) {
        buf[n++] = (uint8_t)b;
    }
    if (n > 0) {
        deck_link_rx(buf, n);
    }
}

static bool link_cmd(int argc, char **argv)
{
    static const char *const names[] = {"off", "on", "self-test"};
    if (argc == 1) {
        deck_printf(" uart %s, tx D1 (PB10) rx D0 (PB11)\r\n line errors %lu, bytes lost %lu\r\n", names[mode],
                    (unsigned long)line_errors, (unsigned long)rx_lost);
        return true;
    }
    if (argc == 3 && strcmp(argv[1], "uart") == 0) {
        if (deck_link_in_remote_cmd()) {
            deck_puts("link: not from the other board\r\n"); /* it would cut its own reply off */
            return true;
        }
        if (strcmp(argv[2], "on") == 0) {
            set_mode(MODE_ON);
        } else if (strcmp(argv[2], "off") == 0) {
            set_mode(MODE_OFF);
        } else if (strcmp(argv[2], "test") == 0) {
            set_mode(MODE_LOOP);
        } else {
            return false;
        }
        deck_printf("link uart %s\r\n", names[mode]);
        return true;
    }
    if (argc == 2 && strcmp(argv[1], "help") == 0) {
        deck_puts("link uart on|off    Arduino header D0/D1\r\n"
                  "link uart test      link to itself, no wires needed\r\n");
        return true;
    }
    return false;
}

/* Shown by the other board, and read out by the K10's "security node report". */
static size_t telem(char *buf, size_t len)
{
    int n = snprintf(buf, len, "refused=%lu drop=%lu mic=%d", (unsigned long)deck_link_status()->rejected,
                     (unsigned long)deck_stats.events_dropped, h573_mic_live());
    return n > 0 ? (size_t)n : 0;
}

void h573_link_init(void)
{
    deck_link_set_telem_extra(telem);
    deck_link_set_port_cmd(link_cmd);
    set_mode(MODE_ON);
}

/* The Ethernet jack (CN8): the H573's MAC and the board's PHY over RMII,
 * polled from the main loop, no interrupts. One frame per buffer, copied in
 * and out, which is plenty for the deck's own traffic.
 *
 * RMII: PA1 REF_CLK, PA2 MDIO, PC1 MDC, PA7 CRS_DV, PC4 RXD0, PC5 RXD1,
 *       PG11 TX_EN, PG13 TXD0, PG12 TXD1 (UM3143, table of I/O assignment) */
#include <string.h>

#include "main.h"

#include "deck.h"
#include "deck_crypto.h"
#include "deck_net.h"
#include "h573_eth.h"

#define BUF_LEN 1536u
#define RX_BUFS (ETH_RX_DESC_CNT + 1u)
#define LINK_LOOK_MS 200u
#define SEND_MS 5u

/* PHY registers: the first two are standard, the third is the LAN8742's. */
#define PHY_BMCR 0u
#define PHY_BMCR_ANEG ((1u << 12) | (1u << 9)) /* negotiate, starting now */
#define PHY_BMSR 1u
#define PHY_BMSR_LINK (1u << 2)
#define PHY_BMSR_ANEG_DONE (1u << 5)
#define PHY_ID1 2u
#define PHY_SCSR 31u /* bits 4:2: speed and duplex found */

static ETH_HandleTypeDef heth;
static ETH_DMADescTypeDef rx_desc[ETH_RX_DESC_CNT], tx_desc[ETH_TX_DESC_CNT];
static uint8_t rx_buf[RX_BUFS][BUF_LEN] __attribute__((aligned(4)));
static bool rx_used[RX_BUFS];
static uint8_t tx_buf[BUF_LEN] __attribute__((aligned(4)));
static uint32_t phy;
static uint32_t id[3];
static deck_net_driver_t drv = {.name = "ethernet"};

/* The frame being read: filled by HAL_ETH_RxLinkCallback(). */
static uint8_t *in;
static size_t in_max, in_len;

void h573_eth_read_id(void) { memcpy(id, (const void *)UID_BASE, sizeof id); }

void HAL_ETH_MspInit(ETH_HandleTypeDef *h)
{
    (void)h;
    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_GPIOC_CLK_ENABLE();
    __HAL_RCC_GPIOG_CLK_ENABLE();
    GPIO_InitTypeDef g = {
        .Mode = GPIO_MODE_AF_PP, .Pull = GPIO_NOPULL, .Speed = GPIO_SPEED_FREQ_VERY_HIGH, .Alternate = GPIO_AF11_ETH};
    g.Pin = GPIO_PIN_1 | GPIO_PIN_2 | GPIO_PIN_7;
    HAL_GPIO_Init(GPIOA, &g);
    g.Pin = GPIO_PIN_1 | GPIO_PIN_4 | GPIO_PIN_5;
    HAL_GPIO_Init(GPIOC, &g);
    g.Pin = GPIO_PIN_11 | GPIO_PIN_12 | GPIO_PIN_13;
    HAL_GPIO_Init(GPIOG, &g);
    __HAL_RCC_ETH_CLK_ENABLE();
    __HAL_RCC_ETHTX_CLK_ENABLE();
    __HAL_RCC_ETHRX_CLK_ENABLE();
}

/* ---------------------------------------------------------- receiving */

void HAL_ETH_RxAllocateCallback(uint8_t **buff)
{
    *buff = NULL;
    for (unsigned i = 0; i < RX_BUFS; i++) {
        if (!rx_used[i]) {
            rx_used[i] = true;
            *buff = rx_buf[i];
            return;
        }
    }
}

/* Called for each piece of a frame. Copies it out and frees the buffer. */
void HAL_ETH_RxLinkCallback(void **start, void **end, uint8_t *buff, uint16_t len)
{
    if (*start == NULL) { /* first piece */
        *start = *end = buff;
        in_len = 0;
    }
    if (in_len + len <= in_max) {
        memcpy(in + in_len, buff, len);
        in_len += len;
    } else {
        in_len = in_max + 1u; /* too long: drop it */
    }
    rx_used[(size_t)(buff - rx_buf[0]) / BUF_LEN] = false;
}

static size_t eth_recv(uint8_t *frame, size_t max)
{
    void *start;
    in = frame;
    in_max = max;
    while (heth.gState == HAL_ETH_STATE_STARTED && HAL_ETH_ReadData(&heth, &start) == HAL_OK) {
        uint32_t error;
        HAL_ETH_GetRxDataErrorCode(&heth, &error);
        if (error == 0 && in_len <= max && in_len >= 14u) {
            return in_len;
        }
    }
    return 0;
}

/* ------------------------------------------------------------ sending */

static bool eth_send(const uint8_t *frame, size_t len)
{
    if (heth.gState != HAL_ETH_STATE_STARTED || len > BUF_LEN) {
        return false;
    }
    memcpy(tx_buf, frame, len);
    ETH_BufferTypeDef b = {.buffer = tx_buf, .len = len, .next = NULL};
    ETH_TxPacketConfigTypeDef t = {
        .Attributes = ETH_TX_PACKETS_FEATURES_CRCPAD,
        .CRCPadCtrl = ETH_CRC_PAD_INSERT, /* pads short frames to 60 bytes */
        .Length = len,
        .TxBuffer = &b,
    };
    return HAL_ETH_Transmit(&heth, &t, SEND_MS) == HAL_OK;
}

/* --------------------------------------------------------------- link */

/* From scratch at every new link: after a stop with frames still waiting, the
 * driver's place in the buffer ring would no longer match the hardware's. */
static bool mac_restart(void)
{
    memset(rx_used, 0, sizeof rx_used);
    return HAL_ETH_Init(&heth) == HAL_OK;
}

static uint32_t phy_read(uint32_t reg)
{
    uint32_t v = 0;
    return HAL_ETH_ReadPHYRegister(&heth, phy, reg, &v) == HAL_OK ? v : 0;
}

static unsigned eth_link(void)
{
    static uint32_t looked_ms;
    static unsigned mbps;
    uint32_t now = HAL_GetTick();
    if (now - looked_ms < LINK_LOOK_MS) {
        return mbps;
    }
    looked_ms = now;
    /* The link bit stays low after any drop until read, so a cable pulled and
     * put back between two looks still shows as one "down". */
    uint32_t s = phy_read(PHY_BMSR);
    bool up = (s & PHY_BMSR_LINK) != 0 && (s & PHY_BMSR_ANEG_DONE) != 0;
    if (up == (mbps != 0)) {
        return mbps;
    }
    if (!up) {
        HAL_ETH_Stop(&heth);
        mbps = 0;
        return 0;
    }
    if (!mac_restart()) {
        return 0;
    }
    uint32_t mode = phy_read(PHY_SCSR) >> 2 & 7u;
    ETH_MACConfigTypeDef mac;
    HAL_ETH_GetMACConfig(&heth, &mac);
    mac.Speed = (mode & 2u) ? ETH_SPEED_100M : ETH_SPEED_10M;
    mac.DuplexMode = (mode & 4u) ? ETH_FULLDUPLEX_MODE : ETH_HALFDUPLEX_MODE;
    HAL_ETH_SetMACConfig(&heth, &mac);
    if (HAL_ETH_Start(&heth) != HAL_OK) {
        return 0;
    }
    mbps = (mode & 2u) ? 100u : 10u;
    return mbps;
}

/* --------------------------------------------------------------- init */

static bool find_phy(void)
{
    for (phy = 0; phy < 32u; phy++) {
        uint32_t v = phy_read(PHY_ID1);
        if (v != 0 && v != 0xFFFFu) {
            return true;
        }
    }
    return false;
}

void h573_eth_init(void)
{
    /* The board has no address of its own: make a private one from the chip's
     * ID, the same at every start, without giving the ID away. */
    uint8_t h[32];
    deck_sha256(id, sizeof id, h);
    memcpy(drv.mac, h, 6);
    drv.mac[0] = (uint8_t)((drv.mac[0] & 0xFCu) | 2u); /* local, one station */

    heth.Instance = ETH;
    heth.Init.MACAddr = drv.mac;
    heth.Init.MediaInterface = HAL_ETH_RMII_MODE;
    heth.Init.TxDesc = tx_desc;
    heth.Init.RxDesc = rx_desc;
    heth.Init.RxBuffLen = BUF_LEN;
    if (!mac_restart() || !find_phy()) {
        deck_log(DECK_LOG_ERROR, "NET", "Ethernet hardware not answering");
        return;
    }
    HAL_ETH_WritePHYRegister(&heth, phy, PHY_BMCR, PHY_BMCR_ANEG);
    drv.send = eth_send;
    drv.recv = eth_recv;
    drv.link = eth_link;
    deck_net_init(&drv);
}

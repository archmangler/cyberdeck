/* The on-board digital microphone (U20): SAI1 in PDM mode, PD11 clock, PD6
 * data, into a circular DMA buffer read from the main loop. No interrupts.
 *
 * The microphone sleeps without its clock. h573_mic_live() turns true before
 * the clock starts and false after it stops; the blue LED and the screen's
 * "MIC LIVE" follow it and nothing else can switch them off. */
#include <string.h>

#include "main.h"

#include "deck.h"
#include "deck_link.h"
#include "deck_listen.h"
#include "deck_port.h"
#include "h573_mic.h"

#define BUF_LEN 61440u /* 160 ms at 384 kB/s */
#define BYTES_PER_MS 384u
#define SPARE 6144u    /* 16 ms: closer than this to being overwritten counts as lost */

static uint8_t buf[BUF_LEN] __attribute__((aligned(4)));
static SAI_HandleTypeDef sai;
static DMA_HandleTypeDef dma;
static DMA_NodeTypeDef node;
static DMA_QListTypeDef list;
static uint32_t at, read_ms, waiting; /* bytes left unread at read_ms */
static volatile bool live;

bool h573_mic_live(void) { return live; }

static bool clock_on(void)
{
    /* 25 MHz / 5 * 68.8128 / 7 = 49.152 MHz; SAI1 makes 3.072 MHz of it. */
    RCC_PeriphCLKInitTypeDef c = {.PeriphClockSelection = RCC_PERIPHCLK_SAI1,
                                  .Sai1ClockSelection = RCC_SAI1CLKSOURCE_PLL3P};
    c.PLL3.PLL3Source = RCC_PLL3_SOURCE_HSE;
    c.PLL3.PLL3M = 5;
    c.PLL3.PLL3N = 68;
    c.PLL3.PLL3FRACN = 6658;
    c.PLL3.PLL3P = 7;
    c.PLL3.PLL3Q = 28;
    c.PLL3.PLL3R = 28;
    c.PLL3.PLL3RGE = RCC_PLL3_VCIRANGE_2;
    c.PLL3.PLL3VCOSEL = RCC_PLL3_VCORANGE_WIDE;
    c.PLL3.PLL3ClockOut = RCC_PLL3_DIVP;
    return HAL_RCCEx_PeriphCLKConfig(&c) == HAL_OK;
}

static bool dma_on(void)
{
    __HAL_RCC_GPDMA1_CLK_ENABLE();
    DMA_NodeConfTypeDef n = {.NodeType = DMA_GPDMA_LINEAR_NODE};
    n.Init.Request = GPDMA1_REQUEST_SAI1_A;
    n.Init.BlkHWRequest = DMA_BREQ_SINGLE_BURST;
    n.Init.Direction = DMA_PERIPH_TO_MEMORY;
    n.Init.SrcInc = DMA_SINC_FIXED;
    n.Init.DestInc = DMA_DINC_INCREMENTED;
    n.Init.SrcDataWidth = DMA_SRC_DATAWIDTH_BYTE;
    n.Init.DestDataWidth = DMA_DEST_DATAWIDTH_BYTE;
    n.Init.SrcBurstLength = n.Init.DestBurstLength = 1;
    n.Init.Priority = DMA_HIGH_PRIORITY;
    n.Init.TransferEventMode = DMA_TCEM_BLOCK_TRANSFER;
    n.Init.TransferAllocatedPort = DMA_SRC_ALLOCATED_PORT0 | DMA_DEST_ALLOCATED_PORT0;
    n.Init.Mode = DMA_NORMAL;
    n.SrcAddress = (uint32_t)&SAI1_Block_A->DR;
    n.DstAddress = (uint32_t)buf;
    n.DataSize = BUF_LEN;
    memset(&list, 0, sizeof list);
    memset(&dma, 0, sizeof dma);
    dma.Instance = GPDMA1_Channel3;
    dma.InitLinkedList.Priority = DMA_HIGH_PRIORITY;
    dma.InitLinkedList.LinkStepMode = DMA_LSM_FULL_EXECUTION;
    dma.InitLinkedList.LinkAllocatedPort = DMA_LINK_ALLOCATED_PORT0;
    dma.InitLinkedList.TransferEventMode = DMA_TCEM_LAST_LL_ITEM_TRANSFER;
    dma.InitLinkedList.LinkedListMode = DMA_LINKEDLIST_CIRCULAR;
    return HAL_DMAEx_List_BuildNode(&n, &node) == HAL_OK && HAL_DMAEx_List_InsertNode_Tail(&list, &node) == HAL_OK &&
           HAL_DMAEx_List_SetCircularMode(&list) == HAL_OK && HAL_DMAEx_List_Init(&dma) == HAL_OK &&
           HAL_DMAEx_List_LinkQ(&dma, &list) == HAL_OK;
}

static bool sai_on(void)
{
    /* As in ST's driver for this board: an 8-bit slot per microphone of the
     * pair, of which ours is the first. */
    memset(&sai, 0, sizeof sai);
    sai.Instance = SAI1_Block_A;
    sai.Init.AudioFrequency = SAI_AUDIO_FREQUENCY_MCKDIV;
    sai.Init.Mckdiv = 8;
    sai.Init.MonoStereoMode = SAI_STEREOMODE;
    sai.Init.AudioMode = SAI_MODEMASTER_RX;
    sai.Init.NoDivider = SAI_MASTERDIVIDER_DISABLE;
    sai.Init.Protocol = SAI_FREE_PROTOCOL;
    sai.Init.DataSize = SAI_DATASIZE_8;
    sai.Init.FirstBit = SAI_FIRSTBIT_LSB;
    sai.Init.ClockStrobing = SAI_CLOCKSTROBING_FALLINGEDGE;
    sai.Init.Synchro = SAI_ASYNCHRONOUS;
    sai.Init.SynchroExt = SAI_SYNCEXT_DISABLE;
    sai.Init.OutputDrive = SAI_OUTPUTDRIVE_DISABLE;
    sai.Init.FIFOThreshold = SAI_FIFOTHRESHOLD_1QF;
    sai.Init.CompandingMode = SAI_NOCOMPANDING;
    sai.Init.TriState = SAI_OUTPUT_NOTRELEASED;
    sai.Init.PdmInit.Activation = ENABLE;
    sai.Init.PdmInit.MicPairsNbr = 1;
    sai.Init.PdmInit.ClockEnable = SAI_PDM_CLOCK1_ENABLE;
    sai.FrameInit.FrameLength = 16;
    sai.FrameInit.ActiveFrameLength = 1;
    sai.FrameInit.FSDefinition = SAI_FS_STARTFRAME;
    sai.FrameInit.FSPolarity = SAI_FS_ACTIVE_HIGH;
    sai.FrameInit.FSOffset = SAI_FS_FIRSTBIT;
    sai.SlotInit.SlotSize = SAI_SLOTSIZE_DATASIZE;
    sai.SlotInit.SlotNumber = 2;
    sai.SlotInit.SlotActive = SAI_SLOTACTIVE_0;
    __HAL_RCC_SAI1_CLK_ENABLE();
    if (HAL_SAI_Init(&sai) != HAL_OK) {
        return false;
    }
    __HAL_LINKDMA(&sai, hdmarx, dma);
    return HAL_SAI_Receive_DMA(&sai, buf, BUF_LEN) == HAL_OK;
}

static bool mic_start(void)
{
    live = true;
    deck_port_led_set(0, deck_port_led_get(0)); /* any LED call lights the blue one */
    __HAL_RCC_GPIOD_CLK_ENABLE();
    if (!clock_on() || !dma_on() || !sai_on()) {
        return false; /* the caller stops us */
    }
    GPIO_InitTypeDef g = {.Pin = GPIO_PIN_6 | GPIO_PIN_11,
                          .Mode = GPIO_MODE_AF_PP,
                          .Pull = GPIO_NOPULL,
                          .Speed = GPIO_SPEED_FREQ_HIGH,
                          .Alternate = GPIO_AF2_SAI1};
    HAL_GPIO_Init(GPIOD, &g);
    at = waiting = 0;
    read_ms = HAL_GetTick();
    return true;
}

static void mic_stop(void)
{
    HAL_GPIO_DeInit(GPIOD, GPIO_PIN_6 | GPIO_PIN_11); /* no clock, no sound */
    if (sai.Instance != NULL) {
        HAL_SAI_DMAStop(&sai);
        HAL_SAI_DeInit(&sai);
    }
    if (dma.Instance != NULL) {
        HAL_DMAEx_List_DeInit(&dma);
    }
    __HAL_RCC_SAI1_CLK_DISABLE();
    memset(buf, 0, sizeof buf);
    live = false;
    deck_port_led_set(0, deck_port_led_get(0));
}

static size_t mic_read(uint8_t *pdm, size_t max)
{
    uint32_t head = (uint32_t)(dma.Instance->CDAR - (uint32_t)buf) % BUF_LEN;
    uint32_t now = HAL_GetTick();
    size_t n = (head + BUF_LEN - at) % BUF_LEN;
    n = n > 4u ? n - 4u : 0; /* the last bytes may still be on their way */
    bool lost = now - read_ms >= BUF_LEN / BYTES_PER_MS || waiting + (now - read_ms) * BYTES_PER_MS > BUF_LEN - SPARE;
    read_ms = now;
    if (lost) {
        at = head;
        waiting = 0;
        return DECK_LISTEN_GAP;
    }
    waiting = n > max ? n - max : 0;
    n -= waiting;
    for (size_t i = 0; i < n; i++) {
        pdm[i] = buf[at];
        buf[at] = 0;
        at = at + 1u < BUF_LEN ? at + 1u : 0;
    }
    return n;
}

static const deck_listen_mic_t mic = {mic_start, mic_stop, mic_read};

/* The K10 has the speaker and the camera: it raises the alarm. */
static void alert(deck_listen_alert_t what)
{
    deck_link_send_intent(what == DECK_LISTEN_SOUND ? "alert sound" : "alert beacon");
}

static bool quiet_intent(const char *intent)
{
    if (strcmp(intent, "hush") != 0) {
        return false;
    }
    deck_listen_hush();
    return true;
}

void h573_mic_init(void)
{
    deck_link_set_quiet_intent(quiet_intent);
    deck_listen_init(&mic, alert);
}

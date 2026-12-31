/* The deck link's key and random numbers on the H573I-DK.
 *
 * The key is kept in the last 8 KB sector of the internal flash, which the
 * linker script leaves out of the program. Flashing DeckOS does not touch it.
 * It is readable through the debug port while the chip's PRODUCT_STATE is
 * Open: this keeps the link safe, not the key from someone with a debugger. */
#include <string.h>

#include "main.h"

#include "deck.h"
#include "deck_crypto.h"
#include "deck_port.h"

#define KEY_ADDR 0x081FE000u /* bank 2, sector 127 */

typedef struct {
    uint32_t magic, zero[3];
    uint8_t key[32];
    uint8_t check[16]; /* start of SHA-256(magic..key) */
} record_t; /* four 16-byte flash words */

#define MAGIC 0x314B4C44u /* "DLK1" */
_Static_assert(sizeof(record_t) == 64, "flash is written in 16-byte words");

static void digest(const record_t *r, uint8_t out[16])
{
    uint8_t d[32];
    deck_sha256(r, offsetof(record_t, check), d);
    memcpy(out, d, 16);
}

bool deck_port_key_load(uint8_t key[32])
{
    record_t r;
    uint8_t want[16];
    memcpy(&r, (const void *)KEY_ADDR, sizeof r);
    digest(&r, want);
    bool ok = r.magic == MAGIC && memcmp(want, r.check, sizeof want) == 0;
    if (ok) {
        memcpy(key, r.key, sizeof r.key);
    }
    deck_wipe(&r, sizeof r);
    return ok;
}

bool deck_port_key_save(const uint8_t *key)
{
    FLASH_EraseInitTypeDef erase = {
        .TypeErase = FLASH_TYPEERASE_SECTORS, .Banks = FLASH_BANK_2, .Sector = 127, .NbSectors = 1};
    uint32_t bad;
    record_t r = {.magic = MAGIC};

    if (HAL_FLASH_Unlock() != HAL_OK) {
        return false;
    }
    bool ok = HAL_FLASHEx_Erase(&erase, &bad) == HAL_OK;
    if (ok && key != NULL) {
        memcpy(r.key, key, sizeof r.key);
        digest(&r, r.check);
        for (uint32_t at = 0; ok && at < sizeof r; at += 16u) {
            ok = HAL_FLASH_Program(FLASH_TYPEPROGRAM_QUADWORD, KEY_ADDR + at, (uint32_t)&r + at) == HAL_OK;
        }
    }
    HAL_FLASH_Lock();
    HAL_ICACHE_Invalidate(); /* it caches flash data too */
    if (ok && key != NULL) {
        ok = memcmp(&r, (const void *)KEY_ADDR, sizeof r) == 0;
    }
    deck_wipe(&r, sizeof r);
    return ok;
}

/* The chip's true random number generator, started on first use. */
static bool hw_random(uint8_t *buf, size_t len)
{
    static RNG_HandleTypeDef rng;
    if (rng.Instance == NULL) {
        RCC_OscInitTypeDef osc = {.OscillatorType = RCC_OSCILLATORTYPE_HSI48, .HSI48State = RCC_HSI48_ON};
        RCC_PeriphCLKInitTypeDef clk = {.PeriphClockSelection = RCC_PERIPHCLK_RNG,
                                        .RngClockSelection = RCC_RNGCLKSOURCE_HSI48};
        if (HAL_RCC_OscConfig(&osc) != HAL_OK || HAL_RCCEx_PeriphCLKConfig(&clk) != HAL_OK) {
            return false;
        }
        __HAL_RCC_RNG_CLK_ENABLE();
        rng.Instance = RNG;
        rng.Init.ClockErrorDetection = RNG_CED_ENABLE;
        if (HAL_RNG_Init(&rng) != HAL_OK) {
            rng.Instance = NULL;
            return false;
        }
    }
    while (len > 0) {
        uint32_t w;
        if (HAL_RNG_GenerateRandomNumber(&rng, &w) != HAL_OK) {
            return false;
        }
        size_t n = len < 4 ? len : 4;
        memcpy(buf, &w, n);
        buf += n;
        len -= n;
    }
    return true;
}

bool deck_port_random(uint8_t *buf, size_t len)
{
    if (hw_random(buf, len)) {
        return true;
    }
    /* A repeated nonce would undo the link's security, so stop rather than guess. */
    deck_log(DECK_LOG_ERROR, "SEC", "random generator failed");
    Error_Handler();
    return false;
}

bool deck_port_console_local(void) { return true; } /* only the ST-LINK's USB serial port */

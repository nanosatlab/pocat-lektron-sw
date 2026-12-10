/**
 * @file target_test_persist.c
 * @brief Campaign state kept across reboots in the RTC backup registers (NOT flight software).
 *
 * @details
 * The production modules keep static state, so the campaign reboots the board between cases
 * (TS-5) and must remember where it is. The state lives in the RTC backup registers, which
 * survive NVIC_SystemReset(), the watchdog reset and the RESET button (but not a power cycle,
 * which starts a new run, by design). `periph_rtc_init()` uses only RTC_BKP_DR0 (value 0x32F2)
 * and `HAL_RTC_Init()` does not clear the backup domain, so DR16..DR31 are free.
 *
 * ### Backup register map
 * | Register | Content |
 * |----------|---------|
 * | DR16 | magic 0x77545431 ("wTT1"): the state below is valid |
 * | DR17 | run id |
 * | DR18 | position: suite (bits 0-7), case (bits 8-15), phase (bits 16-23) |
 * | DR19 | suite pass (bits 0-15), suite fail (bits 16-31) |
 * | DR20 | suite blocked (bits 0-15), boot number (bits 16-31) |
 * | DR21 | run pass |
 * | DR22 | run fail |
 * | DR23 | run blocked |
 * | DR24 | flags: bit 0 case in progress, bit 1 campaign done, bits 8-15 unplanned resets |
 * | DR25-DR31 | scratch registers of the running case (tt_scratch_get / tt_scratch_set) |
 */

#include "tt_internal.h"
#include "stm32l4xx_hal.h"
#include "periph.h"

/** @brief Value of DR16 when the campaign state is valid. */
#define TT_MAGIC 0x77545431u
/** @brief First backup register index used by the campaign (DR16). */
#define TT_BKP_BASE 16u
/** @brief Backup register index of the first scratch register (DR25). */
#define TT_BKP_SCRATCH 25u

/**
 * @brief Reads backup register DRn.
 * @param n Register number (0-31).
 * @return Its value.
 */
static uint32_t bkp_read(uint32_t n)
{
    return HAL_RTCEx_BKUPRead(&hrtc, n);
}

/**
 * @brief Writes backup register DRn.
 * @param n Register number (0-31).
 * @param v Value to write.
 */
static void bkp_write(uint32_t n, uint32_t v)
{
    HAL_RTCEx_BKUPWrite(&hrtc, n, v);
}

void tt_persist_init(void)
{
    __HAL_RCC_PWR_CLK_ENABLE();
    HAL_PWR_EnableBkUpAccess();
}

bool tt_persist_valid(void)
{
    return bkp_read(TT_BKP_BASE) == TT_MAGIC;
}

void tt_persist_load(tt_pstate_t *s)
{
    uint32_t pos = bkp_read(TT_BKP_BASE + 2u);
    uint32_t sp  = bkp_read(TT_BKP_BASE + 3u);
    uint32_t sb  = bkp_read(TT_BKP_BASE + 4u);
    s->run_id    = bkp_read(TT_BKP_BASE + 1u);
    s->suite     = pos & 0xFFu;
    s->cs        = (pos >> 8) & 0xFFu;
    s->phase     = (pos >> 16) & 0xFFu;
    s->s_pass    = sp & 0xFFFFu;
    s->s_fail    = sp >> 16;
    s->s_blocked = sb & 0xFFFFu;
    s->boot_n    = sb >> 16;
    s->pass      = bkp_read(TT_BKP_BASE + 5u);
    s->fail      = bkp_read(TT_BKP_BASE + 6u);
    s->blocked   = bkp_read(TT_BKP_BASE + 7u);
    s->flags     = bkp_read(TT_BKP_BASE + 8u);
}

void tt_persist_store(const tt_pstate_t *s)
{
    bkp_write(TT_BKP_BASE + 1u, s->run_id);
    bkp_write(TT_BKP_BASE + 2u, (s->suite & 0xFFu) | ((s->cs & 0xFFu) << 8) | ((s->phase & 0xFFu) << 16));
    bkp_write(TT_BKP_BASE + 3u, (s->s_pass & 0xFFFFu) | (s->s_fail << 16));
    bkp_write(TT_BKP_BASE + 4u, (s->s_blocked & 0xFFFFu) | (s->boot_n << 16));
    bkp_write(TT_BKP_BASE + 5u, s->pass);
    bkp_write(TT_BKP_BASE + 6u, s->fail);
    bkp_write(TT_BKP_BASE + 7u, s->blocked);
    bkp_write(TT_BKP_BASE + 8u, s->flags);
    bkp_write(TT_BKP_BASE, TT_MAGIC);
}

uint32_t tt_pstate_unplanned(const tt_pstate_t *s)
{
    return (s->flags >> TT_F_UNPLANNED_SHIFT) & 0xFFu;
}

uint32_t tt_scratch_get(unsigned i)
{
    return (i < TT_SCRATCH_COUNT) ? bkp_read(TT_BKP_SCRATCH + i) : 0u;
}

void tt_scratch_set(unsigned i, uint32_t v)
{
    if (i < TT_SCRATCH_COUNT) {
        bkp_write(TT_BKP_SCRATCH + i, v);
    }
}

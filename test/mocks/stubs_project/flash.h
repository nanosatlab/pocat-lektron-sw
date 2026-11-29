/**
 * @file flash.h (test stub)
 * @brief Minimal stand-in for include/utils/flash.h, on the include path of test_ht_handling only.
 * @note Modified on 2026-11-25: the HT geometry now comes from the real flash_map.h (flash step 1).
 *
 * @details
 * The real flash.h pulls in obc.h and the FreeRTOS headers, which
 * test_ht_handling (built with NO_FAKES) doesn't link. This stub shadows it so
 * any include of "flash.h" in the suite only gets the memory map. It no longer
 * defines its own HT address or size: those come from flash_map.h
 * (`FLASH_REGION_HT`, `FLASH_HT_BASE`, `FLASH_HT_SIZE`), the same as on the
 * target. `FLASH_PAGE_SIZE` comes from stubs_hal/stm32l4xx_hal.h.
 */
#ifndef MOCK_FLASH_H
#define MOCK_FLASH_H

#include "stm32l4xx_hal.h"   /* FLASH_PAGE_SIZE */
#include "flash_map.h"       /* FLASH_REGION_HT, FLASH_HT_BASE, FLASH_HT_SIZE, FLASH_MAP_PAGE_SIZE */

#endif

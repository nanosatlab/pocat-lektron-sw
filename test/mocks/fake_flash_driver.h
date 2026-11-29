/**
 * @file fake_flash_driver.h
 * @brief Fake of the low-level flash driver (src/utils/flash.c) over a RAM copy of the 1 MB internal flash.
 * @date 2026-10-23
 * @note Modified on 2026-11-25: region + offset driver API (flash step 1), old-map flash_read_old(), param_store_write() stub.
 *
 * @details
 * The OBDH task is the only caller of the real driver functions. Those
 * functions touch STM32 flash registers and can't run on a PC. This fake
 * implements them on a RAM image and keeps the same rules as flash.c:
 *
 * | Function            | Addressing                | Behaviour (same as flash.c)                                                  |
 * |---------------------|---------------------------|------------------------------------------------------------------------------|
 * | `flash_read`        | region + offset           | copies bytes out                                                             |
 * | `flash_program`     | region + offset           | `HAL_ERROR` if the address or length isn't a multiple of 8, or the target isn't erased (0xFF) |
 * | `flash_erase_page`  | region + offset           | sets the whole 2 KB page containing the offset to 0xFF                       |
 * | `flash_write`       | absolute address, old map | read-modify-write: the new bytes replace the old ones, the rest of the page stays |
 * | `flash_read_old`    | absolute address, old map | copies bytes out                                                             |
 *
 * Range rules, as in flash.c: a region call returns `HAL_ERROR` if the range
 * leaves its region of flash_map.h, and program/erase also refuse the
 * write-once region (`FLASH_REGION_UNIT`). An old-map call returns `HAL_ERROR`
 * outside `OLD_MAP_BASE .. OLD_MAP_BASE + OLD_MAP_SIZE`. A refused call
 * touches nothing, but is still counted.
 *
 * Every call is counted, and the absolute address of the last call is kept.
 * An error can be injected into write, program and erase.
 *
 * It also provides `param_store_write()`, which obdh.c calls for
 * `FLASH_PARAM_WRITE`. The stub only counts calls: the parameter store has
 * its own logic and isn't under test in test_obdh.
 *
 * Use it **instead of** fake_obdh_requests.c when the real OBDH task and the
 * real obdh_requests.c are under test (test_obdh). The other fake replaces
 * the requests themselves.
 */
#ifndef FAKE_FLASH_DRIVER_H
#define FAKE_FLASH_DRIVER_H
#include <stdint.h>
#include "stm32l4xx_hal.h"
#include "flash.h"

#define FAKE_FLASH_DRIVER_BASE 0x08000000u   /**< First address of the image. */
#define FAKE_FLASH_DRIVER_SIZE 0x00100000u   /**< 1 MB, the internal flash of the STM32L476RG. */

/** @brief Resets the image to erased flash (all 0xFF), zeroes the counters, and removes the injected error. Call it in `setUp()`. */
void fake_flash_driver_reset(void);

/**
 * @brief Returns a pointer into the image at flash address @p addr, to preset bytes or check results.
 * @details An address outside 0x08000000..0x080FFFFF fails the test.
 */
uint8_t *fake_flash_driver_mem(uint32_t addr);

/**
 * @brief Makes write, program and erase return @p err without touching the image. Reads still work.
 * @param err For example `HAL_ERROR`; `HAL_OK` turns injection off.
 */
void fake_flash_driver_inject_error(HAL_StatusTypeDef err);

/** @brief Number of calls since the last reset, one counter per driver function. */
typedef struct {
    int read;     /**< flash_read() calls. */
    int read_old; /**< flash_read_old() calls. */
    int write;    /**< flash_write() calls. */
    int program;  /**< flash_program() calls. */
    int erase;    /**< flash_erase_page() calls. */
    int param;    /**< param_store_write() calls. */
} fake_flash_driver_counts_t;

/** @brief Returns the call counters. */
fake_flash_driver_counts_t fake_flash_driver_counts(void);

/** @brief Returns the absolute address passed to (or computed by) the most recent driver call, of any kind. 0 for an invalid region. */
uint32_t fake_flash_driver_last_addr(void);

#endif

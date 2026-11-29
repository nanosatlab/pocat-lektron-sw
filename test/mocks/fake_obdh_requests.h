/**
 * @file fake_obdh_requests.h
 * @brief Fake of the OBDH flash requests, backed by a RAM copy of the whole 1 MB internal flash, with a call log.
 * @date 2026-10-23
 * @note Modified on 2026-11-25: region + offset API of obdh_requests.h (flash step 1), old-map requests, parameter writes.
 *
 * @details
 * On the satellite, `obdh_*_request()` (include/subsystems/obdh/obdh_requests.h)
 * sends a request to the OBDH task and blocks until OBDH has accessed the
 * flash. This fake serves the request immediately from a RAM image instead.
 * Tests can then read what was written, or preset bytes before running the
 * code.
 *
 * | Request                          | Addressing                  | Effect on the image                                    |
 * |----------------------------------|-----------------------------|--------------------------------------------------------|
 * | `obdh_read_request`              | region + offset             | copies bytes out                                       |
 * | `obdh_program_request`           | region + offset             | ANDs bytes in (programming can only clear bits)        |
 * | `obdh_erase_program_request`     | region + offset             | sets the 2 KB page to 0xFF, then ANDs bytes in         |
 * | `obdh_write_request`             | absolute address, old map   | copies bytes in (like flash_write's read-modify-write) |
 * | `obdh_read_old_request`          | absolute address, old map   | copies bytes out                                       |
 * | `obdh_param_write_request`       | parameter ID                | logged only; the image is not touched                  |
 *
 * The range rules are the same as the real flash driver (src/utils/flash.c),
 * so a fake that is more permissive than the target can't hide a bug:
 * - a region request must stay inside its region of flash_map.h, and
 *   program/erase refuse the write-once region (`FLASH_REGION_UNIT`);
 * - an old-map request must stay inside `OLD_MAP_BASE .. OLD_MAP_BASE + OLD_MAP_SIZE`
 *   (flash.h).
 * A request with NULL data, length 0, or a range outside these limits returns
 * `HAL_ERROR`, and nothing is copied.
 *
 * Every call is logged (operation, region, offset, absolute address, length),
 * even calls that fail. For region requests `addr` is region base + offset,
 * so a test can compare it with an absolute address such as `FLASH_HT_BASE`.
 *
 * @note The older suite test_ht_handling uses mocks/mock_obdh_requests.c
 * instead, which covers only the HT region. Never link both into one suite.
 */
#ifndef FAKE_OBDH_REQUESTS_H
#define FAKE_OBDH_REQUESTS_H
#include <stddef.h>
#include <stdint.h>
#include "obdh_requests.h"

#define FAKE_FLASH_BASE 0x08000000u   /**< First address of the image (start of internal flash). */
#define FAKE_FLASH_SIZE 0x00100000u   /**< Image size: the full 1 MB of the STM32L476RG. */

/** @brief Which request was made. */
typedef enum {
    FAKE_OBDH_READ,          /**< obdh_read_request (region + offset). */
    FAKE_OBDH_WRITE,         /**< obdh_write_request (old map, absolute address). */
    FAKE_OBDH_PROGRAM,       /**< obdh_program_request (region + offset). */
    FAKE_OBDH_ERASE_PROGRAM, /**< obdh_erase_program_request (region + offset). */
    FAKE_OBDH_READ_OLD,      /**< obdh_read_old_request (old map, absolute address). */
    FAKE_OBDH_PARAM_WRITE    /**< obdh_param_write_request (parameter ID in `offset`). */
} fake_obdh_op_t;

/** @brief Value of `region` in the log for requests that don't use a region (old map, parameters). */
#define FAKE_OBDH_NO_REGION FLASH_REGION_COUNT

/** @brief One entry of the call log. */
typedef struct {
    fake_obdh_op_t    op;     /**< Request type. */
    flash_region_id_t region; /**< Region passed by the caller, or FAKE_OBDH_NO_REGION. */
    uint32_t          offset; /**< Offset inside the region; the parameter ID for FAKE_OBDH_PARAM_WRITE; 0 for old-map requests. */
    uint32_t          addr;   /**< Absolute flash address: region base + offset, or the old-map address passed. 0 if the region is invalid. */
    size_t            len;    /**< Length passed by the caller. */
} fake_obdh_call_t;

/** @brief Resets the image to erased flash (all 0xFF), clears the call log, and removes any injected error. Call it in `setUp()`. */
void fake_obdh_reset(void);

/**
 * @brief Makes every later request fail with @p err without touching the image.
 * @param err For example `HAL_ERROR` or `HAL_BUSY`; `HAL_OK` turns injection off.
 */
void fake_obdh_inject_error(HAL_StatusTypeDef err);

/**
 * @brief Returns a pointer into the image at flash address @p addr, to read results or preset bytes.
 * @return NULL if @p addr is outside 0x08000000..0x080FFFFF.
 * @code
 * fake_obdh_flash(DEPLOYMENT_STATE_ADDR)[0] = 0xAA;            // preset before the code runs
 * TEST_ASSERT_EQUAL_UINT8(OBC_STATE_SM, fake_obdh_flash(CURRENT_STATE_ADDR)[0]);  // check after
 * const uint8_t *slot0 = fake_obdh_flash(FLASH_HT_BASE);        // start of a region
 * @endcode
 */
uint8_t *fake_obdh_flash(uint32_t addr);

/** @brief Returns the number of requests made since the last reset (at most 256 are stored). */
int  fake_obdh_call_count(void);

/** @brief Returns log entry @p i (0 = oldest). An index out of range fails the test. */
fake_obdh_call_t fake_obdh_call_at(int i);

#endif

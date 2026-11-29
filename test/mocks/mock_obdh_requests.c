/**
 * @file mock_obdh_requests.c
 * @brief OBDH request fake restricted to the HT region, over fake_flash_memory[] (test_ht_handling only).
 * @note Modified on 2026-11-25: region + offset API of obdh_requests.h (flash step 1).
 *
 * @details
 * Implements the three region requests that ht_handling.c uses. Any region
 * other than `FLASH_REGION_HT`, or a range that leaves it, returns `HAL_ERROR`
 * (the real flash driver refuses it too). In strict mode, an unaligned
 * program or a 0→1 bit transition without erase fails the test.
 * `fake_flash_memory[offset]` is the byte at that offset of the HT region.
 */
#include "obdh_requests.h"
#include "fake_flash_memory.h"
#include "unity.h"
#include <stdbool.h>
#include <string.h>

static HAL_StatusTypeDef injected_error = HAL_OK;

/** @brief Makes every later erase/program request fail with @p err (`HAL_OK` turns it off). Reads are not affected. */
void mock_obdh_inject_error(HAL_StatusTypeDef err) {
    injected_error = err;
}

/** @brief True if [offset, offset + len) is inside the HT region and @p region is FLASH_REGION_HT. */
static bool ht_range(flash_region_id_t region, uint32_t offset, size_t len) {
    return region == FLASH_REGION_HT && offset <= FLASH_HT_SIZE && len <= FLASH_HT_SIZE - offset;
}

/** @brief Programs @p len bytes at @p offset (AND, as real flash can only clear bits); strict mode checks alignment and erased target. */
static void program_bytes(uint32_t offset, const uint8_t *data, size_t len) {
    if (mock_strict_mode) {
        TEST_ASSERT_EQUAL_MESSAGE(0, len % 8, "Flash programming must be 8-byte aligned (double-word)");
        TEST_ASSERT_EQUAL_MESSAGE(0, offset % 8, "Flash destination offset must be 8-byte aligned");
    }
    for (size_t i = 0; i < len; i++) {
        uint8_t old_val = fake_flash_memory[offset + i];
        uint8_t new_val = data[i];
        if (mock_strict_mode) {
            TEST_ASSERT_MESSAGE((old_val & new_val) == new_val || old_val == 0xFF, "Flash bit transition error: STM32 Flash can only change 1 to 0 without erasing!");
        }
        fake_flash_memory[offset + i] &= new_val;
    }
    mock_program_count++;
    mock_op_counter++;
}

HAL_StatusTypeDef obdh_erase_program_request(flash_region_id_t region, uint32_t offset, const uint8_t *data, size_t len) {
    if (injected_error != HAL_OK) return injected_error;
    if (mock_power_dead()) return HAL_ERROR;
    if (!ht_range(region, offset, len)) return HAL_ERROR;

    // Simulate Erase of the whole page containing offset
    uint32_t page_offset = offset - (offset % FLASH_MAP_PAGE_SIZE);
    memset(&fake_flash_memory[page_offset], 0xFF, FLASH_MAP_PAGE_SIZE);
    mock_erase_count++;
    mock_op_counter++;

    // A power cut could happen exactly after erase, before programming!
    if (mock_power_dead()) return HAL_ERROR;

    program_bytes(offset, data, len);
    return HAL_OK;
}

HAL_StatusTypeDef obdh_program_request(flash_region_id_t region, uint32_t offset, const uint8_t *data, size_t len) {
    if (injected_error != HAL_OK) return injected_error;
    if (mock_power_dead()) return HAL_ERROR;
    if (!ht_range(region, offset, len)) return HAL_ERROR;

    program_bytes(offset, data, len);
    return HAL_OK;
}

HAL_StatusTypeDef obdh_read_request(flash_region_id_t region, uint32_t offset, uint8_t *data, size_t len) {
    if (!ht_range(region, offset, len)) return HAL_ERROR;
    memcpy(data, &fake_flash_memory[offset], len);
    return HAL_OK;
}

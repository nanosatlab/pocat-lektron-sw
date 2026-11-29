/**
 * @file fake_flash_driver.c
 * @brief RAM implementation of the flash driver (flash_read / flash_program / flash_erase_page / flash_write / flash_read_old). See fake_flash_driver.h.
 * @date 2026-10-23
 * @note Modified on 2026-11-25: region + offset driver API (flash step 1).
 */
#include "fake_flash_driver.h"
#include "param_store.h"
#include "unity.h"
#include <stdbool.h>
#include <string.h>

/** @brief Base, size and write policy of one region, copied from flash_map.h (same table as src/utils/flash.c). */
typedef struct {
    uint32_t      base;
    uint32_t      size;
    flash_store_t store;
} fake_region_t;

static const fake_region_t regions[FLASH_REGION_COUNT] = {
#define FAKE_REGION_ENTRY(id, base, size, owner, store) [id] = { (base), (size), (store) },
    FLASH_REGIONS(FAKE_REGION_ENTRY)
#undef FAKE_REGION_ENTRY
};

/** @brief RAM copy of the internal flash. Index 0 is address FAKE_FLASH_DRIVER_BASE. */
static uint8_t image[FAKE_FLASH_DRIVER_SIZE];
static HAL_StatusTypeDef injected = HAL_OK;
static fake_flash_driver_counts_t counts;
static uint32_t last_addr;

void fake_flash_driver_reset(void)
{
    memset(image, 0xFF, sizeof(image));
    injected = HAL_OK;
    memset(&counts, 0, sizeof(counts));
    last_addr = 0;
}

/**
 * @brief Converts a flash address range to an offset in the image, or fails the test if it falls outside the flash.
 * @details Only called after the region / old-map checks, so it can only
 * fail on a bug in this fake or in a test helper.
 */
static uint32_t offset_of(uint32_t addr, uint32_t len)
{
    TEST_ASSERT_TRUE_MESSAGE(addr >= FAKE_FLASH_DRIVER_BASE &&
                             (uint64_t)addr - FAKE_FLASH_DRIVER_BASE + len <= FAKE_FLASH_DRIVER_SIZE,
                             "fake_flash_driver: address outside internal flash");
    return addr - FAKE_FLASH_DRIVER_BASE;
}

uint8_t *fake_flash_driver_mem(uint32_t addr) { return &image[offset_of(addr, 0)]; }
void fake_flash_driver_inject_error(HAL_StatusTypeDef err) { injected = err; }
fake_flash_driver_counts_t fake_flash_driver_counts(void) { return counts; }
uint32_t fake_flash_driver_last_addr(void) { return last_addr; }

/**
 * @brief Same check as region_range() in flash.c, and sets last_addr.
 * @param write true for program and erase, which the write-once region refuses.
 * @param addr  Receives the absolute address of the first byte when the range is valid.
 */
static bool region_range(flash_region_id_t region, uint32_t offset, uint32_t n_bytes, bool write, uint32_t *addr)
{
    if ((uint32_t)region >= (uint32_t)FLASH_REGION_COUNT) { last_addr = 0; return false; }
    const fake_region_t *r = &regions[region];
    last_addr = r->base + offset;
    if (write && r->store == FLASH_STORE_ONCE) return false;
    if (offset > r->size || n_bytes > r->size - offset) return false;
    *addr = r->base + offset;
    return true;
}

/** @brief Same check as old_map_range() in flash.c. */
static bool old_map_range(uint32_t addr, uint32_t n_bytes)
{
    return addr >= OLD_MAP_BASE && addr - OLD_MAP_BASE <= OLD_MAP_SIZE &&
           n_bytes <= OLD_MAP_SIZE - (addr - OLD_MAP_BASE);
}

/* ---- Region calls ---- */

HAL_StatusTypeDef flash_read(flash_region_id_t region, uint32_t offset, uint8_t *data, uint32_t n_bytes)
{
    uint32_t addr;
    counts.read++;
    if (!region_range(region, offset, n_bytes, false, &addr)) return HAL_ERROR;
    memcpy(data, &image[offset_of(addr, n_bytes)], n_bytes);
    return HAL_OK;
}

HAL_StatusTypeDef flash_program(flash_region_id_t region, uint32_t offset, const uint8_t *data, uint32_t n_bytes)
{
    uint32_t addr;
    counts.program++;
    if (!region_range(region, offset, n_bytes, true, &addr)) return HAL_ERROR;
    if (injected != HAL_OK) return injected;
    if ((addr % 8u) != 0u || (n_bytes % 8u) != 0u) return HAL_ERROR;   /* double-word programming only */

    uint32_t off = offset_of(addr, n_bytes);
    for (uint32_t i = 0; i < n_bytes; i++) {
        if (image[off + i] != 0xFFu) return HAL_ERROR;                  /* target must be erased */
    }
    memcpy(&image[off], data, n_bytes);
    return HAL_OK;
}

HAL_StatusTypeDef flash_erase_page(flash_region_id_t region, uint32_t offset)
{
    uint32_t addr;
    counts.erase++;
    if (!region_range(region, offset, 1u, true, &addr)) return HAL_ERROR;
    if (injected != HAL_OK) return injected;
    uint32_t off = offset_of(addr, 0);
    memset(&image[off - (off % FLASH_MAP_PAGE_SIZE)], 0xFF, FLASH_MAP_PAGE_SIZE);
    return HAL_OK;
}

/* ---- Old map calls (absolute addresses) ---- */

HAL_StatusTypeDef flash_write(uint32_t data_addr, const uint8_t *data, uint16_t n_bytes)
{
    counts.write++;
    last_addr = data_addr;
    if (!old_map_range(data_addr, n_bytes)) return HAL_ERROR;
    if (injected != HAL_OK) return injected;
    /* The real driver erases and rewrites every page it touches, keeping the
     * bytes outside [data_addr, data_addr + n_bytes): in RAM that is a memcpy. */
    memcpy(&image[offset_of(data_addr, n_bytes)], data, n_bytes);
    return HAL_OK;
}

HAL_StatusTypeDef flash_read_old(uint32_t data_addr, uint8_t *data, uint32_t n_bytes)
{
    counts.read_old++;
    last_addr = data_addr;
    if (!old_map_range(data_addr, n_bytes)) return HAL_ERROR;
    memcpy(data, &image[offset_of(data_addr, n_bytes)], n_bytes);
    return HAL_OK;
}

/* ---- Parameter store stub ---- */

HAL_StatusTypeDef param_store_write(uint8_t id, const uint8_t *value, size_t size)
{
    counts.param++;
    return injected;
}

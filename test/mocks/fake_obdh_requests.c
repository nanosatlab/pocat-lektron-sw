/**
 * @file fake_obdh_requests.c
 * @brief RAM implementation of the obdh_*_request() functions. See fake_obdh_requests.h.
 * @date 2026-10-23
 * @note Modified on 2026-11-25: region + offset API (flash step 1), old-map requests, parameter writes.
 */
#include "fake_obdh_requests.h"
#include "flash.h"   /* OLD_MAP_BASE / OLD_MAP_SIZE */
#include "unity.h"
#include <stdbool.h>
#include <string.h>

#define CALL_LOG_MAX 256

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

static uint8_t image[FAKE_FLASH_SIZE];
static HAL_StatusTypeDef injected = HAL_OK;
static fake_obdh_call_t call_log[CALL_LOG_MAX];
static int call_n;

void fake_obdh_reset(void)
{
    memset(image, 0xFF, sizeof(image));
    injected = HAL_OK;
    call_n = 0;
}

void fake_obdh_inject_error(HAL_StatusTypeDef err) { injected = err; }
int  fake_obdh_call_count(void) { return call_n; }

fake_obdh_call_t fake_obdh_call_at(int i)
{
    TEST_ASSERT_TRUE_MESSAGE(i >= 0 && i < call_n, "fake_obdh: call log index out of range");
    return call_log[i];
}

/** @brief True if [addr, addr + len) lies inside the 1 MB image. */
static bool in_image(uint32_t addr, size_t len)
{
    return addr >= FAKE_FLASH_BASE && (uint64_t)addr - FAKE_FLASH_BASE + len <= FAKE_FLASH_SIZE;
}

uint8_t *fake_obdh_flash(uint32_t addr)
{
    return in_image(addr, 0) ? &image[addr - FAKE_FLASH_BASE] : NULL;
}

/** @brief Absolute address of @p offset in @p region, or 0 if the region ID is invalid (used for the log only). */
static uint32_t region_addr(flash_region_id_t region, uint32_t offset)
{
    return ((uint32_t)region < (uint32_t)FLASH_REGION_COUNT) ? regions[region].base + offset : 0u;
}

/**
 * @brief Same check as region_range() in flash.c: the range lies inside the region, and writes never touch a write-once region.
 * @param write true for program and erase.
 */
static bool region_ok(flash_region_id_t region, uint32_t offset, size_t len, bool write)
{
    if ((uint32_t)region >= (uint32_t)FLASH_REGION_COUNT) return false;
    const fake_region_t *r = &regions[region];
    if (write && r->store == FLASH_STORE_ONCE) return false;
    return offset <= r->size && len <= r->size - offset;
}

/** @brief Same check as old_map_range() in flash.c: the range lies inside the old map pages. */
static bool old_map_ok(uint32_t addr, size_t len)
{
    return addr >= OLD_MAP_BASE && addr - OLD_MAP_BASE <= OLD_MAP_SIZE &&
           len <= OLD_MAP_SIZE - (addr - OLD_MAP_BASE);
}

static void log_call(fake_obdh_op_t op, flash_region_id_t region, uint32_t offset, uint32_t addr, size_t len)
{
    if (call_n < CALL_LOG_MAX) {
        call_log[call_n] = (fake_obdh_call_t){ .op = op, .region = region, .offset = offset, .addr = addr, .len = len };
        call_n++;
    }
}

/** @brief Common argument checks: injected error first, then NULL data or zero length. Returns HAL_OK when the request may proceed. */
static HAL_StatusTypeDef precheck(const void *data, size_t len)
{
    if (injected != HAL_OK) return injected;
    if (data == NULL || len == 0) return HAL_ERROR;
    return HAL_OK;
}

/* ---- Region requests ---- */

HAL_StatusTypeDef obdh_read_request(flash_region_id_t region, uint32_t offset, uint8_t *data, size_t length)
{
    uint32_t addr = region_addr(region, offset);
    log_call(FAKE_OBDH_READ, region, offset, addr, length);
    HAL_StatusTypeDef st = precheck(data, length);
    if (st != HAL_OK) return st;
    if (!region_ok(region, offset, length, false)) return HAL_ERROR;
    memcpy(data, &image[addr - FAKE_FLASH_BASE], length);
    return HAL_OK;
}

HAL_StatusTypeDef obdh_program_request(flash_region_id_t region, uint32_t offset, const uint8_t *data, size_t length)
{
    uint32_t addr = region_addr(region, offset);
    log_call(FAKE_OBDH_PROGRAM, region, offset, addr, length);
    HAL_StatusTypeDef st = precheck(data, length);
    if (st != HAL_OK) return st;
    if (!region_ok(region, offset, length, true)) return HAL_ERROR;
    for (size_t i = 0; i < length; i++) image[addr - FAKE_FLASH_BASE + i] &= data[i];
    return HAL_OK;
}

HAL_StatusTypeDef obdh_erase_program_request(flash_region_id_t region, uint32_t offset, const uint8_t *data, size_t length)
{
    uint32_t addr = region_addr(region, offset);
    log_call(FAKE_OBDH_ERASE_PROGRAM, region, offset, addr, length);
    HAL_StatusTypeDef st = precheck(data, length);
    if (st != HAL_OK) return st;
    if (!region_ok(region, offset, length, true)) return HAL_ERROR;
    uint32_t off = addr - FAKE_FLASH_BASE;
    memset(&image[off - (off % FLASH_MAP_PAGE_SIZE)], 0xFF, FLASH_MAP_PAGE_SIZE);
    for (size_t i = 0; i < length; i++) image[off + i] &= data[i];
    return HAL_OK;
}

/* ---- Old map requests (absolute addresses) ---- */

HAL_StatusTypeDef obdh_write_request(uint32_t address, const uint8_t *data, size_t length)
{
    log_call(FAKE_OBDH_WRITE, FAKE_OBDH_NO_REGION, 0u, address, length);
    HAL_StatusTypeDef st = precheck(data, length);
    if (st != HAL_OK) return st;
    if (!old_map_ok(address, length)) return HAL_ERROR;
    memcpy(&image[address - FAKE_FLASH_BASE], data, length);
    return HAL_OK;
}

HAL_StatusTypeDef obdh_read_old_request(uint32_t address, uint8_t *data, size_t length)
{
    log_call(FAKE_OBDH_READ_OLD, FAKE_OBDH_NO_REGION, 0u, address, length);
    HAL_StatusTypeDef st = precheck(data, length);
    if (st != HAL_OK) return st;
    if (!old_map_ok(address, length)) return HAL_ERROR;
    memcpy(data, &image[address - FAKE_FLASH_BASE], length);
    return HAL_OK;
}

/* ---- Parameter store ---- */

HAL_StatusTypeDef obdh_param_write_request(uint8_t id, const uint8_t *data, size_t length)
{
    log_call(FAKE_OBDH_PARAM_WRITE, FAKE_OBDH_NO_REGION, id, 0u, length);
    return precheck(data, length);
}

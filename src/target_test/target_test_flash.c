/**
 * @file target_test_flash.c
 * @brief Flash helpers of the on-target test image: region erase for suites (NOT flight software).
 *
 * @details
 * Only data regions are touched, only through the flash driver (TS-13); never the code, backup
 * image, staging area or unit data. A page that is already blank (all 0xFF) is not erased again,
 * which saves time and flash wear. The calls bypass the spy and the simulation of
 * target_test_wraps.c (they use the `__real_` functions), so setup and teardown never count as
 * the behaviour under test.
 */

#include "tt_internal.h"
#include "flash.h"

HAL_StatusTypeDef __real_flash_erase_page(flash_region_id_t region, uint32_t offset);
HAL_StatusTypeDef __real_flash_read(flash_region_id_t region, uint32_t offset, uint8_t *data, uint32_t n_bytes);

/** @brief Region table of tt_region_bit_t, in bit order. */
static const flash_region_id_t s_bit_region[] = {
    FLASH_REGION_HT, FLASH_REGION_PAYLOAD, FLASH_REGION_PARAM_B, FLASH_REGION_OBC_LOG, FLASH_REGION_PARAM_A
};

int tt_region_id(tt_region_bit_t bit)
{
    for (unsigned i = 0; i < sizeof(s_bit_region) / sizeof(s_bit_region[0]); i++) {
        if (bit == (1u << i)) { return (int)s_bit_region[i]; }
    }
    return -1;
}

/**
 * @brief Whether one 2 KB page of a region is entirely 0xFF.
 * @param region Region.
 * @param page   Page offset (multiple of FLASH_MAP_PAGE_SIZE).
 * @return true if blank; false if not, or if it cannot be read (then it is erased anyway).
 */
static bool page_is_blank(flash_region_id_t region, uint32_t page)
{
    uint8_t buf[256];
    for (uint32_t off = 0; off < FLASH_MAP_PAGE_SIZE; off += sizeof(buf)) {
        if (__real_flash_read(region, page + off, buf, sizeof(buf)) != HAL_OK) { return false; }
        for (unsigned i = 0; i < sizeof(buf); i++) {
            if (buf[i] != 0xFFu) { return false; }
        }
    }
    return true;
}

bool tt_erase_regions(uint32_t mask)
{
    bool ok = true;
    for (unsigned i = 0; i < sizeof(s_bit_region) / sizeof(s_bit_region[0]); i++) {
        if ((mask & (1u << i)) == 0u) { continue; }
        flash_region_id_t r = s_bit_region[i];
        uint32_t size = flash_region_size(r);
        for (uint32_t page = 0; page < size; page += FLASH_MAP_PAGE_SIZE) {
            tt_kick();
            if (page_is_blank(r, page)) { continue; }
            if (__real_flash_erase_page(r, page) != HAL_OK) { ok = false; }
        }
    }
    tt_spy_reset();
    return ok;
}

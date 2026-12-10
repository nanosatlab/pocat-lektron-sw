/**
 * @file target_test_wraps.c
 * @brief Linker wrappers (`-Wl,--wrap=`) around the flash driver: spy and simulated faults, for the on-target test image (NOT flight software).
 *
 * @details
 * The flash driver calls made by OTHER object files (ring.o, param_store.o, the test suites) are
 * redirected here by the linker. By default every wrapper passes the call through to the real
 * function unchanged, so the real driver and the real chip are used (TS-8). Two optional layers
 * can be switched on by a case:
 * - **Spy** (inj=spy): counts the page erases per page and logs the flash_program calls, to check
 *   *how* a module uses the driver (one erase per page per lap, trailer programmed last).
 * - **Simulation** (inj=sim): makes a call fail on purpose, to check the module's behaviour under
 *   a simulated fault. Such cases are reported as "behaviour under a simulated fault".
 *
 * The spy and simulation state is plain RAM, cleared at every boot, so a case never sees the
 * state of an earlier one (TS-5). Calls made inside flash.c itself are not wrapped (the linker
 * only redirects references between object files); no case relies on that.
 */

#include "tt_internal.h"
#include "flash.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>

/** @brief Pages a region can have in the spy table (HT and PAYLOAD have 32). */
#define TT_SPY_PAGES 32u
/** @brief Size of the flash_program log. */
#define TT_SPY_LOG 64u
/** @brief Most simulated erase failures, read-failure ranges. */
#define TT_SIM_MAX 4u

/** @brief One logged flash_program call. */
typedef struct {
    uint32_t offset;   /**< Offset in the region. */
    uint16_t len;      /**< Length in bytes (saturated at 65535). */
    int8_t   region;   /**< Region id. */
} tt_prog_log_t;

/** @brief A region range, for the simulated read failures. */
typedef struct {
    int      region;   /**< Region id, or -1 if unused. */
    uint32_t offset;   /**< First byte. */
    uint32_t len;      /**< Length. */
} tt_range_t;

/** @brief Erase calls per region and page. */
static uint8_t s_erase_count[FLASH_REGION_COUNT][TT_SPY_PAGES];
/** @brief Log of flash_program calls. */
static tt_prog_log_t s_prog_log[TT_SPY_LOG];
/** @brief Total flash_program calls (can exceed the log size). */
static uint32_t s_prog_calls;
/** @brief Simulation: pages whose erase fails (region -1 = unused slot; offset field holds the page). */
static tt_range_t s_sim_erase[TT_SIM_MAX];
/** @brief Simulation: ranges whose read fails like an ECC double error. */
static tt_range_t s_sim_read[TT_SIM_MAX];
/** @brief Simulation: region of the doubleword programmed with flipped bits, or -1. */
static int s_sim_corrupt_region = -1;
/** @brief Simulation: offset of that doubleword. */
static uint32_t s_sim_corrupt_off;
/** @brief Simulation: a power cut is armed. */
static bool s_cut_armed;
/** @brief Simulation: steps left before the cut. */
static uint32_t s_cut_left;
/** @brief Simulation: the doubleword at the cut is half programmed. */
static bool s_cut_half;
/** @brief Simulation: the cut has happened. */
static bool s_cut_done;

BaseType_t __real_xTaskCreate(TaskFunction_t fn, const char *const name, const configSTACK_DEPTH_TYPE stack, void *const arg, UBaseType_t prio, TaskHandle_t *const handle);
/** @brief Simulation: the xTaskCreate call that fails is the one when this counts down to 1; 0 = disarmed. */
static uint32_t s_sim_task_create_in;
HAL_StatusTypeDef __real_flash_program(flash_region_id_t region, uint32_t offset, const uint8_t *data, uint32_t n_bytes);
HAL_StatusTypeDef __real_flash_erase_page(flash_region_id_t region, uint32_t offset);
HAL_StatusTypeDef __real_flash_read(flash_region_id_t region, uint32_t offset, uint8_t *data, uint32_t n_bytes);
void __real_flash_interface_reset(void);

void tt_spy_reset(void)
{
    for (unsigned r = 0; r < FLASH_REGION_COUNT; r++) {
        for (unsigned p = 0; p < TT_SPY_PAGES; p++) { s_erase_count[r][p] = 0u; }
    }
    s_prog_calls = 0u;
}

void tt_sim_power_on(void)
{
    s_cut_armed = false;
    s_cut_done = false;
}

void tt_sim_clear(void)
{
    for (unsigned i = 0; i < TT_SIM_MAX; i++) { s_sim_erase[i].region = -1; s_sim_read[i].region = -1; }
    s_sim_task_create_in = 0u;
    s_sim_corrupt_region = -1;
    tt_sim_power_on();
}

void tt_wraps_boot_init(void)
{
    tt_spy_reset();
    tt_sim_clear();
}

uint32_t tt_spy_erase_count(int region, uint32_t page_index)
{
    if (region < 0 || region >= (int)FLASH_REGION_COUNT || page_index >= TT_SPY_PAGES) { return 0u; }
    return s_erase_count[region][page_index];
}

uint32_t tt_spy_program_count(void) { return s_prog_calls; }

uint32_t tt_spy_program_offset(uint32_t i) { return (i < s_prog_calls && i < TT_SPY_LOG) ? s_prog_log[i].offset : 0xFFFFFFFFu; }
int      tt_spy_program_region(uint32_t i) { return (i < s_prog_calls && i < TT_SPY_LOG) ? s_prog_log[i].region : -1; }
uint32_t tt_spy_program_len(uint32_t i)    { return (i < s_prog_calls && i < TT_SPY_LOG) ? s_prog_log[i].len : 0u; }

/**
 * @brief Stores a range in the first free slot of a table.
 * @param t      Table of TT_SIM_MAX entries.
 * @param region Region id.
 * @param offset First byte (or page number for the erase table).
 * @param len    Length.
 */
static void range_add(tt_range_t *t, int region, uint32_t offset, uint32_t len)
{
    for (unsigned i = 0; i < TT_SIM_MAX; i++) {
        if (t[i].region < 0) { t[i].region = region; t[i].offset = offset; t[i].len = len; return; }
    }
}

void tt_sim_erase_fails_at(int region, uint32_t page_index) { range_add(s_sim_erase, region, page_index, 0u); }
void tt_sim_read_fails_in(int region, uint32_t offset, uint32_t len) { range_add(s_sim_read, region, offset, len); }

void tt_sim_program_corrupts(int region, uint32_t dw_offset)
{
    s_sim_corrupt_region = region;
    s_sim_corrupt_off = dw_offset;
}

void tt_sim_cut_power_after(uint32_t steps, bool half_programmed)
{
    s_cut_armed = true;
    s_cut_done = false;
    s_cut_left = steps;
    s_cut_half = half_programmed;
}

bool tt_sim_power_is_cut(void) { return s_cut_done; }

/**
 * @brief flash_program() with the spy, the simulated cut and the simulated wrong programming.
 * @param region  Region.
 * @param offset  Offset in the region.
 * @param data    Source.
 * @param n_bytes Length.
 * @return The real driver's result, or HAL_ERROR after a simulated power cut.
 */
HAL_StatusTypeDef __wrap_flash_program(flash_region_id_t region, uint32_t offset, const uint8_t *data, uint32_t n_bytes)
{
    if (s_prog_calls < TT_SPY_LOG) {
        s_prog_log[s_prog_calls].offset = offset;
        s_prog_log[s_prog_calls].len = (n_bytes > 0xFFFFu) ? 0xFFFFu : (uint16_t)n_bytes;
        s_prog_log[s_prog_calls].region = (int8_t)region;
    }
    s_prog_calls++;

    if (s_cut_done) { return HAL_ERROR; }
    if (s_cut_armed) {
        uint32_t dws = n_bytes / 8u;
        if (s_cut_left >= dws) {
            s_cut_left -= dws;
        } else {
            uint32_t good = s_cut_left * 8u;
            if (good > 0u) { (void)__real_flash_program(region, offset, data, good); }
            if (s_cut_half) {
                uint8_t dw[8];
                memcpy(dw, data + good, 4u);
                memset(dw + 4, 0xFF, 4u);
                (void)__real_flash_program(region, offset + good, dw, 8u);
            }
            s_cut_left = 0u;
            s_cut_done = true;
            return HAL_ERROR;
        }
    }
    if ((int)region == s_sim_corrupt_region && s_sim_corrupt_off >= offset &&
        s_sim_corrupt_off < offset + n_bytes && n_bytes <= 256u) {
        uint8_t copy[256];
        memcpy(copy, data, n_bytes);
        copy[s_sim_corrupt_off - offset] ^= 0x07u;   /* three bits wrong */
        return __real_flash_program(region, offset, copy, n_bytes);
    }
    return __real_flash_program(region, offset, data, n_bytes);
}

/**
 * @brief flash_erase_page() with the spy, the simulated erase failures and the simulated cut.
 * @param region Region.
 * @param offset Any offset in the page.
 * @return HAL_ERROR for a simulated page or after a cut (nothing erased), else the real driver's result.
 */
HAL_StatusTypeDef __wrap_flash_erase_page(flash_region_id_t region, uint32_t offset)
{
    uint32_t page = offset / FLASH_MAP_PAGE_SIZE;
    if (region < FLASH_REGION_COUNT && page < TT_SPY_PAGES && s_erase_count[region][page] < 255u) {
        s_erase_count[region][page]++;
    }
    for (unsigned i = 0; i < TT_SIM_MAX; i++) {
        if (s_sim_erase[i].region == (int)region && s_sim_erase[i].offset == page) { return HAL_ERROR; }
    }
    if (s_cut_done) { return HAL_ERROR; }
    if (s_cut_armed) {
        if (s_cut_left == 0u) { s_cut_done = true; return HAL_ERROR; }
        s_cut_left--;
    }
    return __real_flash_erase_page(region, offset);
}

/**
 * @brief flash_read() with the simulated ECC read failures.
 * @param region  Region.
 * @param offset  Offset in the region.
 * @param data    Destination.
 * @param n_bytes Length.
 * @return HAL_ERROR if the range overlaps a simulated failing range, else the real driver's result.
 */
HAL_StatusTypeDef __wrap_flash_read(flash_region_id_t region, uint32_t offset, uint8_t *data, uint32_t n_bytes)
{
    for (unsigned i = 0; i < TT_SIM_MAX; i++) {
        if (s_sim_read[i].region == (int)region && offset < s_sim_read[i].offset + s_sim_read[i].len &&
            s_sim_read[i].offset < offset + n_bytes) {
            return HAL_ERROR;
        }
    }
    return __real_flash_read(region, offset, data, n_bytes);
}

/** @brief flash_interface_reset(): passes through. */
void __wrap_flash_interface_reset(void)
{
    __real_flash_interface_reset();
}

void tt_sim_fail_task_create_in(uint32_t n)
{
    s_sim_task_create_in = n;
}

/**
 * @brief xTaskCreate() with the simulated creation failure.
 * @param fn     Task function.
 * @param name   Task name.
 * @param stack  Stack depth in words.
 * @param arg    Task parameter.
 * @param prio   Priority.
 * @param handle Receives the handle.
 * @return errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY for the armed call, else the real xTaskCreate() result.
 */
BaseType_t __wrap_xTaskCreate(TaskFunction_t fn, const char *const name, const configSTACK_DEPTH_TYPE stack,
                              void *const arg, UBaseType_t prio, TaskHandle_t *const handle)
{
    if (s_sim_task_create_in != 0u) {
        s_sim_task_create_in--;
        if (s_sim_task_create_in == 0u) {
            return errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY;
        }
    }
    return __real_xTaskCreate(fn, name, stack, arg, prio, handle);
}

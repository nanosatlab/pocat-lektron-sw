/**
 * @file target_test_flash_driver.c
 * @brief On-target suite "flash_driver": the flash driver against the real chip (NOT flight software).
 *
 * @details
 * **Context.** Host twin: test/suites/test_flash_driver.c (34 tests), which runs the driver over a fake
 * flash controller that can fail, stay busy or report ECC events at will. The real chip does none of that on
 * demand, so most host tests have no honest board version. The suite keeps what the real chip can show.
 *
 * **Scratch region.** Only the PAYLOAD region (64 KB, unused by the flight software today) is programmed and
 * erased, through the driver; the unit data region is only read (TS-13). The region is erased before and after the
 * suite and at the start of each case.
 *
 * **Classes (34 host tests).**
 * - A (13): `ecc_init_enables_the_interrupt_above_the_kernel_mask`, `ecc_irq_without_a_correction_changes_nothing`,
 *   `ecc_irq_keeps_interrupts_off_when_called_with_them_off`, `ecc_nmi_ignores_an_nmi_without_a_double_error`,
 *   `program_writes_each_doubleword_first_word_first` (outcome only: the order of the two words is not observable),
 *   `program_refuses_what_is_not_whole_doublewords`, `program_over_data_is_refused_before_anything_is_written` (FLS-DRV-120, incl. all-zero data),
 *   `erase_selects_its_page_in_bank_2_and_erases_only_it` (a priority-1 task advances during the erase: the driver sleeps, FLS-DRV-100),
 *   `erase_leaves_the_ecc_interrupt_on` (an observer task samples ECCIE during the erase), `program_leaves_the_ecc_interrupt_on` (after only),
 *   `interface_reset_when_idle_flushes_both_caches` (final state only), `unit_data_is_read_only`, `a_range_outside_its_region_is_refused`.
 * - B[KILL] (1): `interface_reset_after_a_task_deleted_during_an_erase` (a task is deleted in the middle of a real erase, then the interface is reset).
 * - C (20, no code, host_only=20): they need an event the real chip does not produce on demand.
 *   - A real ECC event (a corrected or double error): `ecc_init_counts_a_correction_left_since_reset`, `ecc_init_leaves_a_double_error_to_the_nmi`,
 *     `ecc_irq_records_a_bank_1_address`, `ecc_irq_records_a_bank_2_address`, `ecc_irq_records_a_system_memory_address`, `ecc_irq_leaves_a_double_error_flag_to_the_nmi`,
 *     `flash_read_clears_a_pending_correction_before_the_copy`, `flash_read_reports_a_double_error_the_nmi_counted_before_the_check`,
 *     `flash_read_reports_a_double_error_whose_nmi_has_not_run_yet`, `flash_read_after_an_earlier_double_error_succeeds`.
 *   - The chip failing, staying busy or staying locked: `program_stops_at_a_doubleword_the_chip_refuses`, `program_that_stays_busy_returns_at_its_limit_without_writing_flash_cr`,
 *     `erase_that_stays_busy_returns_at_its_limit_without_writing_flash_cr`, `an_operation_that_lasts_exactly_its_limit_succeeds`, `erase_reports_an_error_and_clears_it`,
 *     `erase_fails_when_flash_cr_stays_locked`, `interface_reset_after_a_task_deleted_during_a_refused_program`, `interface_reset_with_the_flash_stuck_busy_changes_nothing`.
 *   - Dangerous: `erase_with_the_banks_swapped_selects_bank_1` (swapping the banks risks the code).
 *   - Provisional: `error_flags_left_by_an_earlier_operation_are_cleared_first`: no paragraph of RM0351 §3.3.7 was found that gives a safe sequence leaving PGSERR/PGAERR set.
 *   Weaker equivalents on the board: the final-state checks above, and the measured erase and program times printed as TT:INFO (DS10198: erase 24.47 ms max, program 90.76 us per doubleword max).
 *
 * **Isolation.** One boot per case (TS-5). **Context.** Worker task.
 */

#include "tt_harness.h"
#include "FreeRTOS.h"
#include "task.h"
#include "flash.h"
#include "stm32l4xx_hal.h"
#include <string.h>

/** @brief Scratch region of the suite. */
#define SCRATCH FLASH_REGION_PAYLOAD
/** @brief Address of the start of the scratch region (memory-mapped flash, an independent way to read it). */
#define SCRATCH_ADDR ((const volatile uint8_t *)FLASH_PAYLOAD_BASE)

/** @brief Samples taken by the observer task while it ran. */
static volatile uint32_t s_obs_samples;
/** @brief Samples in which ECCIE or the FLASH_IRQn enable bit was off. */
static volatile uint32_t s_obs_off;
/** @brief Set when the erase of the victim task of the B[KILL] case has returned. */
static volatile bool s_victim_returned;

/**
 * @brief Observer task (priority 1): every 1 ms samples whether the ECC interrupt is on.
 * @param arg Unused.
 * @details It only runs while higher-priority tasks sleep, so the number of samples shows that the task that was erasing or programming slept (FLS-DRV-100).
 */
static void observer_task(void *arg)
{
    (void)arg;
    for (;;) {
        s_obs_samples++;
        if ((FLASH->ECCR & FLASH_ECCR_ECCIE) == 0u || NVIC_GetEnableIRQ(FLASH_IRQn) == 0u) { s_obs_off++; }
        vTaskDelay(1);
    }
}

/**
 * @brief Victim task of the B[KILL] case: erases one scratch page and records that it came back (it must not, if it is deleted in the middle).
 * @param arg Unused.
 */
static void victim_task(void *arg)
{
    (void)arg;
    (void)flash_erase_page(SCRATCH, FLASH_MAP_PAGE_SIZE);
    s_victim_returned = true;
    vTaskDelete(NULL);
}

/**
 * @brief Erases the scratch region and clears the spy and the simulated faults: the start state of a case.
 * @param c Case state; a failure is a BLOCKED case.
 * @return true if reached.
 */
static bool setup(tt_case_ctx_t *c)
{
    tt_sim_clear();
    s_obs_samples = 0;
    s_obs_off = 0;
    s_victim_returned = false;
    if (!tt_erase_regions(TT_REGION_PAYLOAD)) {
        tt_block(c, "region_erase_failed");
        return false;
    }
    return true;
}

/**
 * @brief Counts the bytes of a memory-mapped scratch range that differ from a value.
 * @param off   Offset in the scratch region.
 * @param value Expected byte.
 * @param n     Bytes.
 * @return Number of bytes that differ.
 */
static unsigned bytes_not(uint32_t off, uint8_t value, uint32_t n)
{
    unsigned bad = 0;
    for (uint32_t i = 0; i < n; i++) { if (SCRATCH_ADDR[off + i] != value) { bad++; } }
    return bad;
}

/**
 * @brief Checks that FLASH_CR is locked with no operation bit set and both caches are on: the driver's resting state.
 * @param c    Case state.
 * @param name Prefix of the check names.
 */
static void check_resting_state(tt_case_ctx_t *c, const char *name)
{
    tt_check(c, (FLASH->CR & FLASH_CR_LOCK) != 0u, name, "which=cr_locked exp=1 act=0");
    tt_check(c, (FLASH->CR & (FLASH_CR_PG | FLASH_CR_PER | FLASH_CR_STRT)) == 0u, name, "which=no_operation_bit exp=0 act=0x%lX",
             (unsigned long)(FLASH->CR & (FLASH_CR_PG | FLASH_CR_PER | FLASH_CR_STRT)));
    tt_check(c, (FLASH->ACR & FLASH_ACR_ICEN) != 0u && (FLASH->ACR & FLASH_ACR_DCEN) != 0u, name, "which=caches_on exp=ICEN+DCEN act=0x%lX",
             (unsigned long)(FLASH->ACR & (FLASH_ACR_ICEN | FLASH_ACR_DCEN)));
}

/**
 * @brief Case "ecc_init_enables_the_interrupt_above_the_kernel_mask": the init enables the correction interrupt just above the kernel's mask and counts nothing.
 * @details
 * - Arrange: `flash_ecc_init()` (main() has already called it once at boot; it is idempotent).
 * - Expected (hdr:flash.h: "The interrupt's priority is above configMAX_SYSCALL_INTERRUPT_PRIORITY"; hostdoc: 4 is the least urgent priority the kernel's critical sections do not mask):
 *   FLASH_ECCR.ECCIE = 1; FLASH_IRQn enabled; its preemption priority is `configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY - 1` (4), which is above the mask; sub-priority 0;
 *   no correction counted.
 * - Host twin: `test_ecc_init_enables_the_interrupt_above_the_kernel_mask`. Injection: none.
 * @param c Case state.
 */
static void case_ecc_init_enables_the_interrupt_above_the_kernel_mask(tt_case_ctx_t *c)
{
    uint32_t corrections_before = flash_ecc_stats().corrections;
    flash_ecc_init();
    uint32_t pre = 0xFFu, sub = 0xFFu;
    HAL_NVIC_GetPriority(FLASH_IRQn, NVIC_GetPriorityGrouping(), &pre, &sub);
    tt_check_eq_u32(c, "eccie", FLASH_ECCR_ECCIE, FLASH->ECCR & FLASH_ECCR_ECCIE);
    tt_check_eq_u32(c, "irq_enabled", 1u, NVIC_GetEnableIRQ(FLASH_IRQn));
    tt_check(c, pre < configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY, "above_kernel_mask", "exp<%u act=%lu", (unsigned)configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY, (unsigned long)pre);
    tt_check_eq_u32(c, "priority", configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY - 1u, pre);
    tt_check_eq_u32(c, "sub_priority", 0u, sub);
    tt_check_eq_u32(c, "corrections", corrections_before, flash_ecc_stats().corrections);
}

/**
 * @brief Case "ecc_irq_without_a_correction_changes_nothing": an interrupt with no correction flagged counts nothing and writes nothing.
 * @details
 * - Arrange: no ECC event is pending on the healthy chip; FLASH_ECCR is read, `flash_ecc_irq()` called, FLASH_ECCR read again.
 * - Expected (hdr:flash.h flash_ecc_irq: handles a correction the hardware flagged; hostdoc): the correction count and the last corrected address are unchanged and FLASH_ECCR reads the same.
 *   (The host test also sets junk address bits; they are read-only on the chip.)
 * - Host twin: `test_ecc_irq_without_a_correction_changes_nothing`. Injection: none.
 * @param c Case state.
 */
static void case_ecc_irq_without_a_correction_changes_nothing(tt_case_ctx_t *c)
{
    flash_ecc_stats_t before = flash_ecc_stats();
    uint32_t eccr = FLASH->ECCR;
    if ((eccr & FLASH_ECCR_ECCC) != 0u) { tt_block(c, "a_correction_is_pending"); return; }
    flash_ecc_irq();
    flash_ecc_stats_t after = flash_ecc_stats();
    tt_check_eq_u32(c, "corrections", before.corrections, after.corrections);
    tt_check_eq_u32(c, "last_corrected", before.last_corrected, after.last_corrected);
    tt_check_eq_u32(c, "eccr", eccr, FLASH->ECCR);
}

/**
 * @brief Case "ecc_irq_keeps_interrupts_off_when_called_with_them_off": called with interrupts already off, the clear leaves them off.
 * @details
 * - Arrange: PRIMASK set (interrupts off), `flash_ecc_irq()` called, PRIMASK read, then restored.
 * - Expected (hostdoc:test_ecc_irq_keeps_interrupts_off_when_called_with_them_off: "restores PRIMASK as it found it instead of turning interrupts on"): PRIMASK still 1 after the call.
 *   Weaker than the host test: no correction can be forced on the chip, so the path that writes FLASH_ECCR is not run.
 * - Host twin: `test_ecc_irq_keeps_interrupts_off_when_called_with_them_off`. Injection: none.
 * @param c Case state.
 */
static void case_ecc_irq_keeps_interrupts_off_when_called_with_them_off(tt_case_ctx_t *c)
{
    __disable_irq();
    flash_ecc_irq();
    uint32_t primask = __get_PRIMASK();
    __enable_irq();
    tt_check_eq_u32(c, "primask_after", 1u, primask);
}

/**
 * @brief Case "ecc_nmi_ignores_an_nmi_without_a_double_error": an NMI with no double error flagged is left to the other handlers.
 * @details
 * - Arrange: no ECC double error is flagged on the healthy chip; `flash_ecc_nmi()` is called directly.
 * - Expected (hdr:flash.h flash_ecc_nmi: "false if it has another cause"): returns false; no detection counted; FLASH_ECCR unchanged.
 * - Host twin: `test_ecc_nmi_ignores_an_nmi_without_a_double_error`. Injection: none.
 * @param c Case state.
 */
static void case_ecc_nmi_ignores_an_nmi_without_a_double_error(tt_case_ctx_t *c)
{
    uint32_t eccr = FLASH->ECCR;
    uint32_t det = flash_ecc_stats().detections;
    if ((eccr & FLASH_ECCR_ECCD) != 0u) { tt_block(c, "a_double_error_is_flagged"); return; }
    tt_check(c, !flash_ecc_nmi(), "returns_false", "exp=false act=true");
    tt_check_eq_u32(c, "detections", det, flash_ecc_stats().detections);
    tt_check_eq_u32(c, "eccr", eccr, FLASH->ECCR);
}

/**
 * @brief Case "program_writes_each_doubleword_first_word_first": a program of two doublewords is stored, and FLASH_CR and the caches are left as the HAL leaves them.
 * @details
 * - Arrange: 16 bytes A0..AF programmed at offset 0x40 of the blank scratch region.
 * - Expected (hdr:flash.h flash_program; RM0351 §3.3.7, §3.3.5): HAL_OK; the 16 bytes read back from the memory-mapped flash; the bytes around stay 0xFF; then FLASH_CR is locked with PG clear and both
 *   caches are on. The order of the two words inside a doubleword is not observable, only its outcome. The program time is printed as `program_us`.
 * - Host twin: `test_program_writes_each_doubleword_first_word_first` (weaker: outcome only). Injection: none.
 * @param c Case state.
 */
static void case_program_writes_each_doubleword_first_word_first(tt_case_ctx_t *c)
{
    if (!setup(c)) { return; }
    uint8_t data[16];
    for (uint32_t i = 0; i < sizeof(data); i++) { data[i] = (uint8_t)(0xA0u + i); }
    uint32_t t0 = tt_now_us();
    HAL_StatusTypeDef st = flash_program(SCRATCH, 0x40u, data, sizeof(data));
    uint32_t dt = tt_now_us() - t0;
    tt_check_eq_i32(c, "status", HAL_OK, (int32_t)st);
    uint8_t back[16];
    for (uint32_t i = 0; i < sizeof(back); i++) { back[i] = SCRATCH_ADDR[0x40u + i]; }
    tt_check_mem(c, "programmed_bytes", data, back, sizeof(data));
    tt_check_eq_u32(c, "before_untouched", 0u, bytes_not(0x00u, 0xFFu, 0x40u));
    tt_check_eq_u32(c, "after_untouched", 0u, bytes_not(0x50u, 0xFFu, 0x30u));
    check_resting_state(c, "after_program");
    tt_note(c, "program_us=%lu", (unsigned long)dt);
}

/**
 * @brief Case "program_refuses_what_is_not_whole_doublewords": a program that is not whole doublewords at doubleword addresses is refused; an empty one succeeds.
 * @details
 * - Arrange: offset 0x44 with 8 bytes; offset 0x40 with 12 bytes; offset 0x40 with 0 bytes.
 * - Expected (hdr:flash.h: "offset ... must be a multiple of 8", "n_bytes ... must be a multiple of 8"; RM0351 §3.3.7; hostdoc: an empty program is legal): HAL_ERROR, HAL_ERROR, HAL_OK;
 *   the scratch region stays blank and FLASH_CR stays locked.
 * - Host twin: `test_program_refuses_what_is_not_whole_doublewords`. Injection: none.
 * @param c Case state.
 */
static void case_program_refuses_what_is_not_whole_doublewords(tt_case_ctx_t *c)
{
    if (!setup(c)) { return; }
    const uint8_t data[16] = { 0u };
    tt_check_eq_i32(c, "misaligned_offset", HAL_ERROR, (int32_t)flash_program(SCRATCH, 0x44u, data, 8u));
    tt_check_eq_i32(c, "length_12", HAL_ERROR, (int32_t)flash_program(SCRATCH, 0x40u, data, 12u));
    tt_check_eq_i32(c, "length_0", HAL_OK, (int32_t)flash_program(SCRATCH, 0x40u, data, 0u));
    tt_check_eq_u32(c, "region_blank", 0u, bytes_not(0u, 0xFFu, 0x100u));
    check_resting_state(c, "after_refusals");
}

/**
 * @brief Case "program_over_data_is_refused_before_anything_is_written": a target that is not erased is refused before anything is programmed, even with all-zero data (spec FLS-DRV-120).
 * @details
 * - Arrange: a doubleword of data programmed at offset 0x48; then 24 zero bytes programmed at offset 0x40 (three doublewords, the second over the data).
 * - Expected (hdr:flash.h: "A destination that is not erased is refused before anything is programmed"; spec FLS-DRV-120; RM0351 §3.3.7: the chip programs all-zero data over anything): HAL_ERROR;
 *   offset 0x40-0x47 still 0xFF; the data at 0x48 unchanged; 0x50-0x57 still 0xFF; FLASH_CR still locked.
 * - Host twin: `test_program_over_data_is_refused_before_anything_is_written`. Injection: none.
 * @param c Case state.
 */
static void case_program_over_data_is_refused_before_anything_is_written(tt_case_ctx_t *c)
{
    if (!setup(c)) { return; }
    const uint8_t used[8] = { 0x12u, 0x34u, 0x56u, 0x78u, 0x9Au, 0xBCu, 0xDEu, 0xF0u };
    const uint8_t zeros[24] = { 0u };
    if (flash_program(SCRATCH, 0x48u, used, sizeof(used)) != HAL_OK) { tt_block(c, "arrange_program_failed"); return; }
    tt_check_eq_i32(c, "status", HAL_ERROR, (int32_t)flash_program(SCRATCH, 0x40u, zeros, sizeof(zeros)));
    tt_check_eq_u32(c, "first_dw_blank", 0u, bytes_not(0x40u, 0xFFu, 8u));
    uint8_t back[8];
    for (uint32_t i = 0; i < 8u; i++) { back[i] = SCRATCH_ADDR[0x48u + i]; }
    tt_check_mem(c, "data_kept", used, back, sizeof(used));
    tt_check_eq_u32(c, "third_dw_blank", 0u, bytes_not(0x50u, 0xFFu, 8u));
    check_resting_state(c, "after_refusal");
}

/**
 * @brief Case "erase_selects_its_page_in_bank_2_and_erases_only_it": an erase erases the page addressed and no other, sleeps while it runs, and leaves FLASH_CR and the caches in their resting state.
 * @details
 * - Arrange: a doubleword of data programmed in each of pages 0, 1 and 2 of the scratch region; the observer task (priority 1) is started; offset 0x800 + 0x123 (inside page 1) is erased.
 * - Expected (hdr:flash.h flash_erase_page: "Erases the 2 KB page ... that contains the given offset", "The calling task sleeps between status checks"; RM0351 §3.3.1 page numbering; FLS-DRV-100):
 *   HAL_OK; page 1 entirely 0xFF; pages 0 and 2 keep their data; the observer ran at least once during the erase (the driver slept, which lets a priority-1 task run); the resting state follows.
 *   The erase time is printed as `erase_us` (DS10198: 24.47 ms max; FLASH_ERASE_LIMIT_MS = 100 ms).
 * - Host twin: `test_erase_selects_its_page_in_bank_2_and_erases_only_it`. Injection: none.
 * @param c Case state.
 */
static void case_erase_selects_its_page_in_bank_2_and_erases_only_it(tt_case_ctx_t *c)
{
    if (!setup(c)) { return; }
    const uint8_t d[8] = { 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u, 0x88u };
    for (uint32_t p = 0; p < 3u; p++) {
        if (flash_program(SCRATCH, p * FLASH_MAP_PAGE_SIZE, d, sizeof(d)) != HAL_OK) { tt_block(c, "arrange_program_failed"); return; }
    }
    TaskHandle_t obs = NULL;
    if (xTaskCreate(observer_task, "OBSV", 256, NULL, 1, &obs) != pdPASS) { tt_block(c, "observer_not_created"); return; }
    vTaskDelay(pdMS_TO_TICKS(5));
    uint32_t samples0 = s_obs_samples;
    uint32_t t0 = tt_now_us();
    HAL_StatusTypeDef st = flash_erase_page(SCRATCH, FLASH_MAP_PAGE_SIZE + 0x123u);
    uint32_t dt = tt_now_us() - t0;
    uint32_t ran = s_obs_samples - samples0;
    vTaskDelete(obs);
    tt_check_eq_i32(c, "status", HAL_OK, (int32_t)st);
    tt_check_eq_u32(c, "page1_blank", 0u, bytes_not(FLASH_MAP_PAGE_SIZE, 0xFFu, FLASH_MAP_PAGE_SIZE));
    uint8_t b0[8], b2[8];
    for (uint32_t i = 0; i < 8u; i++) { b0[i] = SCRATCH_ADDR[i]; b2[i] = SCRATCH_ADDR[2u * FLASH_MAP_PAGE_SIZE + i]; }
    tt_check_mem(c, "page0_kept", d, b0, sizeof(d));
    tt_check_mem(c, "page2_kept", d, b2, sizeof(d));
    tt_check(c, ran >= 1u, "driver_slept_during_erase", "exp>=1 observer run act=%lu", (unsigned long)ran);
    check_resting_state(c, "after_erase");
    tt_note(c, "erase_us=%lu observer_runs=%lu", (unsigned long)dt, (unsigned long)ran);
}

/**
 * @brief Case "erase_leaves_the_ecc_interrupt_on": a page erase leaves the correction interrupt on while it waits.
 * @details
 * - Arrange: one page of the scratch region is programmed so the erase has work; an observer task (priority 1) samples ECCIE and the FLASH_IRQn enable bit every ms; the page is erased.
 * - Expected (hdr:flash.h: the interrupt is above the kernel mask; hostdoc:test_erase_leaves_the_ecc_interrupt_on, spec V15): HAL_OK; the observer sampled at least once during the erase and found the interrupt on every time;
 *   it is still on afterwards.
 * - Host twin: `test_erase_leaves_the_ecc_interrupt_on`. Injection: none.
 * @param c Case state.
 */
static void case_erase_leaves_the_ecc_interrupt_on(tt_case_ctx_t *c)
{
    if (!setup(c)) { return; }
    const uint8_t d[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    if (flash_program(SCRATCH, FLASH_MAP_PAGE_SIZE, d, sizeof(d)) != HAL_OK) { tt_block(c, "arrange_program_failed"); return; }
    flash_ecc_init();
    TaskHandle_t obs = NULL;
    if (xTaskCreate(observer_task, "OBSV", 256, NULL, 1, &obs) != pdPASS) { tt_block(c, "observer_not_created"); return; }
    vTaskDelay(pdMS_TO_TICKS(5));
    uint32_t samples0 = s_obs_samples, off0 = s_obs_off;
    HAL_StatusTypeDef st = flash_erase_page(SCRATCH, FLASH_MAP_PAGE_SIZE);
    uint32_t samples = s_obs_samples - samples0, off = s_obs_off - off0;
    vTaskDelete(obs);
    tt_check_eq_i32(c, "status", HAL_OK, (int32_t)st);
    if (!tt_check(c, samples >= 1u, "samples_taken", "exp>=1 act=%lu", (unsigned long)samples)) { return; }
    tt_check_eq_u32(c, "samples_with_irq_off", 0u, off);
    tt_check_eq_u32(c, "eccie_after", FLASH_ECCR_ECCIE, FLASH->ECCR & FLASH_ECCR_ECCIE);
    tt_check_eq_u32(c, "irq_enabled_after", 1u, NVIC_GetEnableIRQ(FLASH_IRQn));
    tt_note(c, "samples=%lu", (unsigned long)samples);
}

/**
 * @brief Case "program_leaves_the_ecc_interrupt_on": programming doublewords leaves the correction interrupt on afterwards.
 * @details
 * - Arrange: `flash_ecc_init()`; 16 bytes programmed. (A doubleword takes under 0.1 ms, so no task can sample during the program: only the state after is checked.)
 * - Expected (hostdoc:test_program_leaves_the_ecc_interrupt_on, spec V15): HAL_OK; ECCIE = 1 and FLASH_IRQn enabled after the call.
 * - Host twin: `test_program_leaves_the_ecc_interrupt_on` (weaker: after only). Injection: none.
 * @param c Case state.
 */
static void case_program_leaves_the_ecc_interrupt_on(tt_case_ctx_t *c)
{
    if (!setup(c)) { return; }
    uint8_t data[16];
    memset(data, 0xA5u, sizeof(data));
    flash_ecc_init();
    tt_check_eq_i32(c, "status", HAL_OK, (int32_t)flash_program(SCRATCH, 0x40u, data, sizeof(data)));
    tt_check_eq_u32(c, "eccie_after", FLASH_ECCR_ECCIE, FLASH->ECCR & FLASH_ECCR_ECCIE);
    tt_check_eq_u32(c, "irq_enabled_after", 1u, NVIC_GetEnableIRQ(FLASH_IRQn));
}

/**
 * @brief Case "interface_reset_when_idle_flushes_both_caches": after a task deleted between operations, the reset leaves FLASH_CR locked with no operation bit and both caches on.
 * @details
 * - Arrange: the flash is idle; `flash_interface_reset()`.
 * - Expected (hdr:flash.h flash_interface_reset: "clears the operation bits and error flags, locks FLASH_CR, and resets and re-enables the caches"): FLASH_CR locked; PG, PER and STRT clear; error flags clear; ICEN and DCEN set.
 *   (That the caches were reset, not only on, and that no key was written, cannot be seen on the chip.)
 * - Host twin: `test_interface_reset_when_idle_flushes_both_caches` (weaker: final state). Injection: none.
 * @param c Case state.
 */
static void case_interface_reset_when_idle_flushes_both_caches(tt_case_ctx_t *c)
{
    flash_interface_reset();
    check_resting_state(c, "after_reset");
    tt_check_eq_u32(c, "sr_errors", 0u, FLASH->SR & FLASH_FLAG_SR_ERRORS);
}

/**
 * @brief Case "unit_data_is_read_only": unit data can be read but not programmed or erased.
 * @details
 * - Arrange: 8 bytes at offset 0x100 of the unit region are read straight from memory, then `flash_program` and `flash_erase_page` are called on the unit region, then `flash_read`.
 * - Expected (hdr:flash.h: "Unit data, written on the ground, is refused"; flash_map.h FLASH_ACCESS_READ_ONLY): program and erase return HAL_ERROR; `flash_read` returns HAL_OK with the bytes the memory shows;
 *   the bytes are unchanged afterwards; FLASH_CR stays locked (a refused call does not even unlock it).
 * - Host twin: `test_unit_data_is_read_only`. Injection: none.
 * @param c Case state.
 */
static void case_unit_data_is_read_only(tt_case_ctx_t *c)
{
    const volatile uint8_t *unit = (const volatile uint8_t *)FLASH_UNIT_BASE;
    uint8_t before[8], back[8], after[8];
    const uint8_t data[8] = { 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u };
    for (uint32_t i = 0; i < 8u; i++) { before[i] = unit[0x100u + i]; }
    tt_check_eq_i32(c, "program", HAL_ERROR, (int32_t)flash_program(FLASH_REGION_UNIT, 0x100u, data, sizeof(data)));
    tt_check_eq_i32(c, "erase", HAL_ERROR, (int32_t)flash_erase_page(FLASH_REGION_UNIT, 0u));
    tt_check_eq_i32(c, "read", HAL_OK, (int32_t)flash_read(FLASH_REGION_UNIT, 0x100u, back, sizeof(back)));
    tt_check_mem(c, "read_equals_memory", before, back, sizeof(back));
    for (uint32_t i = 0; i < 8u; i++) { after[i] = unit[0x100u + i]; }
    tt_check_mem(c, "unchanged", before, after, sizeof(after));
    tt_check(c, (FLASH->CR & FLASH_CR_LOCK) != 0u, "cr_locked", "exp=1 act=0");
}

/**
 * @brief Case "a_range_outside_its_region_is_refused": a range that does not lie wholly inside its region is refused before any flash is touched.
 * @details
 * - Arrange: reads, a program and an erase that start inside a region and end outside it, a read with a length of 0xFFFFFFFF, and a region id past the table.
 * - Expected (hdr:flash.h: "a range outside the region is refused"; spec FLS-DRV-010): HAL_ERROR for each; `flash_region_size(FLASH_REGION_COUNT)` is 0; no correction counted; FLASH_CR still locked.
 * - Host twin: `test_a_range_outside_its_region_is_refused`. Injection: none.
 * @param c Case state.
 */
static void case_a_range_outside_its_region_is_refused(tt_case_ctx_t *c)
{
    uint8_t buf[16] = { 0u };
    uint32_t corrections = flash_ecc_stats().corrections;
    tt_check_eq_i32(c, "read_past_end", HAL_ERROR, (int32_t)flash_read(FLASH_REGION_HT, FLASH_HT_SIZE - 8u, buf, 16u));
    tt_check_eq_i32(c, "read_huge_length", HAL_ERROR, (int32_t)flash_read(FLASH_REGION_HT, 8u, buf, UINT32_MAX));
    tt_check_eq_i32(c, "program_past_end", HAL_ERROR, (int32_t)flash_program(FLASH_REGION_PARAM_A, FLASH_PARAM_SIZE, buf, 8u));
    tt_check_eq_i32(c, "erase_past_end", HAL_ERROR, (int32_t)flash_erase_page(FLASH_REGION_OBC_LOG, FLASH_OBC_LOG_SIZE));
    tt_check_eq_i32(c, "read_bad_region", HAL_ERROR, (int32_t)flash_read(FLASH_REGION_COUNT, 0u, buf, 8u));
    tt_check_eq_u32(c, "size_of_bad_region", 0u, flash_region_size(FLASH_REGION_COUNT));
    tt_check_eq_u32(c, "corrections", corrections, flash_ecc_stats().corrections);
    tt_check(c, (FLASH->CR & FLASH_CR_LOCK) != 0u, "cr_locked", "exp=1 act=0");
}

/**
 * @brief Case "interface_reset_after_a_task_deleted_during_an_erase": after a task deleted in the middle of a real erase, the reset leaves the interface usable and in its resting state.
 * @details
 * - Arrange (KILL): a victim task (priority 3) starts a page erase of the scratch region; the worker (priority 4) wakes 5 ms later, checks the flash is busy (FLASH_SR.BSY) and deletes the victim;
 *   then `flash_interface_reset()` is called (the OBDH task does it each time it starts).
 * - Expected (hdr:flash.h flash_interface_reset: waits for the operation to end, clears the operation bits and error flags, locks FLASH_CR, re-enables the caches; spec FLS-REQ-070): the victim never returned from its
 *   erase; after the reset FLASH_SR.BSY is clear, FLASH_CR is locked with no operation bit, both caches are on, the page is blank, and a program into it succeeds and reads back.
 *   BLOCKED if the erase was not in progress when the victim was deleted (the harness could not set up the precondition).
 * - Host twin: `test_interface_reset_after_a_task_deleted_during_an_erase`. Injection: kill.
 * @param c Case state.
 */
static void case_interface_reset_after_a_task_deleted_during_an_erase(tt_case_ctx_t *c)
{
    if (!setup(c)) { return; }
    const uint8_t d[8] = { 9, 8, 7, 6, 5, 4, 3, 2 };
    if (flash_program(SCRATCH, FLASH_MAP_PAGE_SIZE, d, sizeof(d)) != HAL_OK) { tt_block(c, "arrange_program_failed"); return; }
    TaskHandle_t victim = NULL;
    if (xTaskCreate(victim_task, "VICT", 256, NULL, 3, &victim) != pdPASS) { tt_block(c, "victim_not_created"); return; }
    vTaskDelay(pdMS_TO_TICKS(5));   /* the victim runs, starts the erase and sleeps inside the driver */
    bool busy = (FLASH->SR & FLASH_SR_BSY) != 0u;
    vTaskDelete(victim);
    if (!busy) { tt_block(c, "erase_not_in_progress_at_kill"); return; }

    flash_interface_reset();
    tt_check(c, !s_victim_returned, "victim_did_not_return", "exp=false act=true");
    tt_check_eq_u32(c, "bsy", 0u, FLASH->SR & FLASH_SR_BSY);
    check_resting_state(c, "after_reset");
    tt_check_eq_u32(c, "page_blank", 0u, bytes_not(FLASH_MAP_PAGE_SIZE, 0xFFu, FLASH_MAP_PAGE_SIZE));
    const uint8_t e[8] = { 1, 1, 2, 3, 5, 8, 13, 21 };
    tt_check_eq_i32(c, "program_after", HAL_OK, (int32_t)flash_program(SCRATCH, FLASH_MAP_PAGE_SIZE, e, sizeof(e)));
    uint8_t back[8];
    for (uint32_t i = 0; i < 8u; i++) { back[i] = SCRATCH_ADDR[FLASH_MAP_PAGE_SIZE + i]; }
    tt_check_mem(c, "readback_after", e, back, sizeof(e));
}

/** @brief Case table of the suite. */
static const tt_case_t s_cases[] = {
    TT_CASE("ecc_init_enables_the_interrupt_above_the_kernel_mask", case_ecc_init_enables_the_interrupt_above_the_kernel_mask, TT_CTX_RUNNER, 0, "hdr:flash.h", "test_ecc_init_enables_the_interrupt_above_the_kernel_mask", "none", NULL),
    TT_CASE("ecc_irq_without_a_correction_changes_nothing",         case_ecc_irq_without_a_correction_changes_nothing,         TT_CTX_RUNNER, 0, "hdr:flash.h", "test_ecc_irq_without_a_correction_changes_nothing", "none", NULL),
    TT_CASE("ecc_irq_keeps_interrupts_off_when_called_with_them_off", case_ecc_irq_keeps_interrupts_off_when_called_with_them_off, TT_CTX_RUNNER, 0, "hostdoc:test_ecc_irq_keeps_interrupts_off_when_called_with_them_off", "test_ecc_irq_keeps_interrupts_off_when_called_with_them_off", "none", NULL),
    TT_CASE("ecc_nmi_ignores_an_nmi_without_a_double_error",        case_ecc_nmi_ignores_an_nmi_without_a_double_error,        TT_CTX_RUNNER, 0, "hdr:flash.h", "test_ecc_nmi_ignores_an_nmi_without_a_double_error", "none", NULL),
    TT_CASE("program_writes_each_doubleword_first_word_first",      case_program_writes_each_doubleword_first_word_first,      TT_CTX_RUNNER, 15000, "RM0351:3.3.7", "test_program_writes_each_doubleword_first_word_first", "none", NULL),
    TT_CASE("program_refuses_what_is_not_whole_doublewords",        case_program_refuses_what_is_not_whole_doublewords,        TT_CTX_RUNNER, 15000, "hdr:flash.h", "test_program_refuses_what_is_not_whole_doublewords", "none", NULL),
    TT_CASE("program_over_data_is_refused_before_anything_is_written", case_program_over_data_is_refused_before_anything_is_written, TT_CTX_RUNNER, 15000, "FLS-DRV-120", "test_program_over_data_is_refused_before_anything_is_written", "none", NULL),
    TT_CASE("erase_selects_its_page_in_bank_2_and_erases_only_it",  case_erase_selects_its_page_in_bank_2_and_erases_only_it,  TT_CTX_RUNNER, 15000, "RM0351:3.3.1", "test_erase_selects_its_page_in_bank_2_and_erases_only_it", "none", NULL),
    TT_CASE("erase_leaves_the_ecc_interrupt_on",                    case_erase_leaves_the_ecc_interrupt_on,                    TT_CTX_RUNNER, 15000, "hdr:flash.h", "test_erase_leaves_the_ecc_interrupt_on", "none", NULL),
    TT_CASE("program_leaves_the_ecc_interrupt_on",                  case_program_leaves_the_ecc_interrupt_on,                  TT_CTX_RUNNER, 15000, "hostdoc:test_program_leaves_the_ecc_interrupt_on", "test_program_leaves_the_ecc_interrupt_on", "none", NULL),
    TT_CASE("interface_reset_when_idle_flushes_both_caches",        case_interface_reset_when_idle_flushes_both_caches,        TT_CTX_RUNNER, 0, "hdr:flash.h", "test_interface_reset_when_idle_flushes_both_caches", "none", NULL),
    TT_CASE("unit_data_is_read_only",                               case_unit_data_is_read_only,                               TT_CTX_RUNNER, 0, "hdr:flash.h", "test_unit_data_is_read_only", "none", NULL),
    TT_CASE("a_range_outside_its_region_is_refused",                case_a_range_outside_its_region_is_refused,                TT_CTX_RUNNER, 0, "FLS-DRV-010", "test_a_range_outside_its_region_is_refused", "none", NULL),
    TT_CASE("interface_reset_after_a_task_deleted_during_an_erase", case_interface_reset_after_a_task_deleted_during_an_erase, TT_CTX_RUNNER, 15000, "FLS-REQ-070", "test_interface_reset_after_a_task_deleted_during_an_erase", "kill", NULL),
};

/** @brief The suite: PAYLOAD erased before and after; one boot per case; 20 host-only tests (class C). */
const tt_suite_t tt_suite_flash_driver = { "flash_driver", TT_REGION_PAYLOAD, true, s_cases, sizeof(s_cases) / sizeof(s_cases[0]), 20u };

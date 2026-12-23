/**
 * @file tt_harness.h
 * @brief Harness API of the on-target test image (NOT flight software): suites, cases, checks, contexts, stubs and persistence.
 *
 * @details
 * Used by the suite files (src/target_test/target_test_<suite>.c) and by the
 * harness itself. The standard the suites follow (TS-1 to TS-14) is in
 * docs/testing/on-target.md.
 *
 * ### Concepts
 * - A **suite** (`tt_suite_t`) is a table of **cases** (`tt_case_t`). Its name is the host suite name without `test_`.
 * - A case function receives a `tt_case_ctx_t` and reports with `tt_check()` and
 *   friends. The first failed check names the failure; the rest still run, but
 *   only the first one is reported. A case that cannot set up its precondition
 *   calls `tt_block()` (result BLOCKED, never used for the behaviour under test).
 * - A case runs in the **runner** task (`TT_CTX_RUNNER`) or inside the **OBC role**
 *   (`TT_CTX_OBC`), a task that plays the OBC task (obc_is_caller() is true in it).
 * - **Isolation** (TS-5): the production modules keep static state, so by default the board
 *   reboots (NVIC_SystemReset) between cases. State that must survive lives in the RTC backup
 *   registers (see target_test_persist.c). A suite with `boot_per_case == false` shares one boot.
 * - **Stubs**: the seven subsystem task entries are replaced by stub bodies (target_test_tasks.c)
 *   that answer the pause/resume protocol and record what they were sent.
 *
 * @warning Bench use only. Compiled only with POCAT_TARGET_TEST.
 */

#ifndef INC_TARGET_TEST_TT_HARNESS_H_
#define INC_TARGET_TEST_TT_HARNESS_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Result of one case (TS-3). There is no ignored or skipped result. */
typedef enum {
    TT_PASS,      /**< Every check held. */
    TT_FAIL,      /**< A check failed, or the case timed out, or the board reset during it. */
    TT_BLOCKED    /**< The harness could not set up the precondition of the case. */
} tt_result_t;

/** @brief Task context a case runs in. */
typedef enum {
    TT_CTX_RUNNER,   /**< The runner task (priority of the transceiver task). Not the OBC task: obc_is_caller() is false. */
    TT_CTX_OBC       /**< The OBC role task (OBC priority and stack): obc_is_caller() is true. */
} tt_ctx_kind_t;

/** @brief Bits of the region mask of a suite: the data regions it may erase before and after its cases (TS-13). */
typedef enum {
    TT_REGION_HT      = 1u << 0,   /**< FLASH_REGION_HT */
    TT_REGION_PAYLOAD = 1u << 1,   /**< FLASH_REGION_PAYLOAD */
    TT_REGION_PARAM_B = 1u << 2,   /**< FLASH_REGION_PARAM_B */
    TT_REGION_OBC_LOG = 1u << 3,   /**< FLASH_REGION_OBC_LOG */
    TT_REGION_PARAM_A = 1u << 4    /**< FLASH_REGION_PARAM_A */
} tt_region_bit_t;

/** @brief Per-case state: the verdict and the text printed after it. */
typedef struct {
    tt_result_t result;     /**< Current verdict; starts as TT_PASS. */
    unsigned    checks;     /**< Number of checks made. */
    char        chk[112];   /**< First failure, "chk=<name> exp=<v> act=<v>"; empty while passing. */
    char        note[80];   /**< Optional "k=v" text set with tt_note(), printed on the TT:CASE line. */
} tt_case_ctx_t;

/** @brief Signature of a case function. */
typedef void (*tt_case_fn_t)(tt_case_ctx_t *c);

/** @brief One case of a suite. All text fields are printed on the TT:CASE line (TS-2) and must hold no spaces. */
typedef struct {
    const char    *name;           /**< Case name: host test name without `test_` (TS-10). */
    tt_case_fn_t   fn;             /**< The case. */
    void         (*pre_scheduler)(uint32_t phase);  /**< Optional: runs before the scheduler starts, with the stored phase (boot cases); NULL for none. */
    tt_ctx_kind_t  ctx;            /**< Task context. */
    uint32_t       timeout_ms;     /**< Time limit (TS-7); 0 means the default of 5000 ms. */
    const char    *req;            /**< Source of the expectation (TS-1/TS-2): ID, hdr:<file>, RM0351§x, README:KI-n, hostdoc:<test> or UNSPECIFIED. */
    const char    *twin;           /**< Host test that checks the same, or "none". */
    const char    *inj;            /**< Injection: none, stub, ctx, boot, raw, spy, sim, time, heap, kill or tick. */
    const char    *kb;             /**< Linked known bug (KB-n / KI-n) or NULL. */
} tt_case_t;

/** @brief A suite: a table of cases that share regions and an isolation policy. */
typedef struct {
    const char       *name;          /**< Suite name (host suite name without `test_`). */
    uint32_t          regions;       /**< OR of tt_region_bit_t erased before and after the suite. */
    bool              boot_per_case; /**< true: the board reboots before every case (TS-5). */
    const tt_case_t  *cases;         /**< Case table. */
    unsigned          n;             /**< Number of cases. */
    unsigned          host_only;     /**< Class C cases: host tests with no on-target version (TS-9), printed as TT:INFO. */
} tt_suite_t;

/** @brief Default time limit of a case when `timeout_ms` is 0. */
#define TT_DEFAULT_TIMEOUT_MS 5000u

/** @brief Builds a tt_case_t row. */
#define TT_CASE(name_, fn_, ctx_, timeout_, req_, twin_, inj_, kb_) \
    { (name_), (fn_), NULL, (ctx_), (timeout_), (req_), (twin_), (inj_), (kb_) }

/* ---- Console, watchdog and clock (also declared in target_test.h) ---- */

/** @brief Prints a `TT:INFO` line; never affects a result. @param fmt printf-style format. */
void tt_info(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/** @brief Refreshes the independent watchdog (IWDG). */
void tt_kick(void);
/** @brief Microsecond counter (TIM5); subtract two readings for an elapsed time. @return Microseconds, wraps after about 71 min. */
uint32_t tt_now_us(void);

/* ---- Checks ---- */

/**
 * @brief Records a check; keeps the first failure.
 * @param c   Case state.
 * @param ok  true if the check holds.
 * @param chk Short name of the check (no spaces).
 * @param fmt printf-style text for "exp=... act=..." printed only if the check fails; may be NULL.
 * @return @p ok.
 */
bool tt_check(tt_case_ctx_t *c, bool ok, const char *chk, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

/**
 * @brief Marks the case BLOCKED: the harness could not set up its precondition.
 * @param c   Case state.
 * @param fmt printf-style reason.
 */
void tt_block(tt_case_ctx_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/**
 * @brief Sets the "k=v" text printed on the case line (measurements, counters).
 * @param c   Case state.
 * @param fmt printf-style text.
 */
void tt_note(tt_case_ctx_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/** @brief Checks two unsigned values are equal; prints both in hex on failure. @return true if equal. */
bool tt_check_eq_u32(tt_case_ctx_t *c, const char *chk, uint32_t exp, uint32_t act);
/** @brief Checks two signed values are equal; prints both on failure. @return true if equal. */
bool tt_check_eq_i32(tt_case_ctx_t *c, const char *chk, int32_t exp, int32_t act);
/** @brief Checks two byte ranges are equal; on failure prints the first differing offset. @return true if equal. */
bool tt_check_mem(tt_case_ctx_t *c, const char *chk, const void *exp, const void *act, size_t n);
/** @brief Checks an unsigned value lies in [exp - tol, exp + tol]; prints all on failure. @return true if inside. */
bool tt_check_near_u32(tt_case_ctx_t *c, const char *chk, uint32_t exp, uint32_t tol, uint32_t act);

/** @brief Shorthand: boolean check whose name is the expression text. */
#define TT_TRUE(c, expr)  tt_check((c), (expr), #expr, "exp=true act=false")

/* ---- Time ---- */

/** @brief Waits @p ms ms, refreshing the IWDG every second and printing a TT:INFO every 10 s (TS-7). Call from a task only. */
void tt_wait_ms(uint32_t ms);

/* ---- Persistence across reboots (TS-5) ---- */

/** @brief Number of scratch registers a case may use with tt_scratch_get()/tt_scratch_set(). */
#define TT_SCRATCH_COUNT 7u

/** @brief Reads scratch register @p i (< TT_SCRATCH_COUNT); it survives reboots inside a run. */
uint32_t tt_scratch_get(unsigned i);
/** @brief Writes scratch register @p i (< TT_SCRATCH_COUNT). */
void tt_scratch_set(unsigned i, uint32_t v);
/** @brief Phase stored for the current case: 0 on its first execution, then the value given to tt_reboot_to_phase(). */
uint32_t tt_phase(void);
/**
 * @brief Reboots the board and continues the same case with a new phase (the case function runs again with tt_phase() == @p phase).
 * @param phase Phase number the next boot will see; must not be 0.
 * @details Prints `TT:REBOOT ... reason=phase`. Does not return.
 */
void tt_reboot_to_phase(uint32_t phase) __attribute__((noreturn));

/* ---- Contexts ---- */

/** @brief Function run in another task context. */
typedef void (*tt_job_fn_t)(void *arg);

/**
 * @brief Runs @p fn inside the OBC role task and waits for it to end.
 * @param fn         Function to run; obc_is_caller() is true inside it.
 * @param arg        Argument for @p fn.
 * @param timeout_ms Time to wait.
 * @return true if @p fn returned in time; false on a timeout (the OBC role task is then stuck: the case must report FAIL and the campaign reboots).
 * @details The first call creates the OBC role task and stores its handle where
 *          main_get_obc_handle() reads it. Call from the runner only.
 */
bool tt_run_as_obc(tt_job_fn_t fn, void *arg, uint32_t timeout_ms);

/* ---- Stub subsystem tasks ---- */

/**
 * @brief Whether the stub of a row answers the pause/resume protocol (default true).
 * @param row       Task table row (tm_task_index_t).
 * @param responsive false makes the stub ignore every notification (it only sleeps). Set it before the tasks are
 *                   created: a stub that is already waiting still answers the next notification.
 */
void tt_stub_set_responsive(unsigned row, bool responsive);
/** @brief OR of every notification value the stub of @p row has received since boot. */
uint32_t tt_stub_last_notification(unsigned row);
/** @brief Number of non-zero notification values the stub of @p row has received since boot. */
uint32_t tt_stub_notify_count(unsigned row);
/** @brief Notification bits the stub of @p row deferred while paused (what tm_check_pause() stored). */
uint32_t tt_stub_deferred(unsigned row);
/** @brief Number of times the stub of @p row has started since boot (a restarted task counts again). */
uint32_t tt_stub_instances(unsigned row);
/** @brief What tm_current_index() returned inside the stub of @p row the last time that stub started (-2 if never started). */
int tt_stub_index_seen(unsigned row);
/** @brief Makes the OBDH row run the real obdh_task() instead of a stub (set before tm_create_tasks()). */
void tt_stub_use_real_obdh(bool real);

/* ---- Regions ---- */

/**
 * @brief Erases every page of the regions in @p mask through the real flash driver.
 * @param mask OR of tt_region_bit_t.
 * @return true if every erase returned HAL_OK. Call from a task (the driver sleeps).
 */
bool tt_erase_regions(uint32_t mask);

/** @brief Region id (FLASH_REGION_*) of the lowest bit of @p bit, as an int, or -1. */
int tt_region_id(tt_region_bit_t bit);

/* ---- Spy and simulated faults on the flash driver (target_test_wraps.c) ---- */

/** @brief Clears the spy counters and logs (they are also reset at every boot). */
void tt_spy_reset(void);
/** @brief Erase calls recorded for page @p page_index of region @p region since the spy was reset. */
uint32_t tt_spy_erase_count(int region, uint32_t page_index);
/** @brief Number of flash_program calls recorded. */
uint32_t tt_spy_program_count(void);
/** @brief Offset (in its region) of the @p i-th recorded flash_program call, or 0xFFFFFFFF if @p i is past the log (log holds 64). */
uint32_t tt_spy_program_offset(uint32_t i);
/** @brief Region of the @p i-th recorded flash_program call, or -1. */
int tt_spy_program_region(uint32_t i);
/** @brief Length of the @p i-th recorded flash_program call, or 0. */
uint32_t tt_spy_program_len(uint32_t i);

/**
 * @brief SIM: makes flash_erase_page of @p region page @p page_index return HAL_ERROR without erasing (up to 4 pages; inj=sim).
 * @param region Region id (FLASH_REGION_*).
 * @param page_index Page number inside the region.
 */
void tt_sim_erase_fails_at(int region, uint32_t page_index);
/**
 * @brief SIM: makes every flash_read that overlaps [@p offset, @p offset + @p len) of @p region return HAL_ERROR, as an ECC double error would (up to 2 ranges; inj=sim).
 * @param region Region id.
 * @param offset First byte of the range, counted from the start of the region.
 * @param len Length of the range in bytes.
 */
void tt_sim_read_fails_in(int region, uint32_t offset, uint32_t len);
/**
 * @brief SIM: the flash_program call that covers the doubleword at @p dw_offset programs it with 3 bits flipped and reports success, so it reads back wrong without an ECC error (inj=sim).
 * @param region Region id.
 * @param dw_offset Offset of the doubleword, counted from the start of the region.
 */
void tt_sim_program_corrupts(int region, uint32_t dw_offset);
/**
 * @brief SIM: cuts the power after @p steps flash steps (an erase or a programmed doubleword is one step); later program and erase calls change nothing and return HAL_ERROR.
 * @param steps Number of steps that complete before the cut.
 * @param half_programmed true: the doubleword being programmed at the cut keeps its first 4 bytes and reads back without an ECC error; false: it is not written.
 * @details A cut inside an erase leaves the page unchanged (a weaker model than a half-erased page).
 */
void tt_sim_cut_power_after(uint32_t steps, bool half_programmed);
/** @brief SIM: true once the simulated power cut has happened. */
bool tt_sim_power_is_cut(void);
/** @brief SIM: power back on: ends the cut and disarms it; the other simulated faults stay. */
void tt_sim_power_on(void);
/**
 * @brief SIM: makes the @p n-th next call of xTaskCreate() (1 = the next one) return errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY without creating a task (inj=sim).
 * @param n Which call fails; 0 disarms.
 */
void tt_sim_fail_task_create_in(uint32_t n);
/** @brief SIM: clears every simulated fault. */
void tt_sim_clear(void);

#ifdef __cplusplus
}
#endif

#endif /* INC_TARGET_TEST_TT_HARNESS_H_ */

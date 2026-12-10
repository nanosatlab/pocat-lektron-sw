/**
 * @file tt_internal.h
 * @brief Internal interfaces between the modules of the on-target test harness (NOT flight software).
 *
 * @details Not for suite files: suites use tt_harness.h. This header ties
 * together the console (target_test.c), the persistent campaign state
 * (target_test_persist.c), the suite table (target_test_registry.c), the stub
 * and OBC role tasks (target_test_tasks.c), the linker wrappers
 * (target_test_wraps.c) and the flash helpers (target_test_flash.c).
 */

#ifndef INC_TARGET_TEST_TT_INTERNAL_H_
#define INC_TARGET_TEST_TT_INTERNAL_H_

#include <stdint.h>
#include <stdbool.h>
#include "tt_harness.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Console ---- */

/**
 * @brief Prints one `TT:` line on UART4 and the ST-LINK virtual COM port.
 * @param prefix Text before the message, for example "TT:CASE ".
 * @param fmt    printf-style format of the message.
 * @param ...    Arguments of @p fmt.
 * @details Lines longer than the line buffer are cut. Safe from several tasks (line mutex once the scheduler runs).
 */
void tt_line(const char *prefix, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/** @brief Reset cause text read at boot ("IWDG", "WWDG", "SOFT", "POR/BOR", "PIN" or "OTHER"). */
const char *tt_reset_cause_text(void);

/* ---- Persistent campaign state (RTC backup registers) ---- */

/** @brief Flag: a case was running when the board reset. */
#define TT_F_IN_PROGRESS  0x01u
/** @brief Flag: the campaign ended; the next reset starts a new run. */
#define TT_F_DONE         0x02u
/** @brief Bit position of the unplanned-reset counter inside the flags word (8 bits). */
#define TT_F_UNPLANNED_SHIFT 8u

/** @brief Campaign state kept across reboots. */
typedef struct {
    uint32_t run_id;      /**< Number of the run (increments with every new run). */
    uint32_t suite;       /**< Index of the current suite in the registry. */
    uint32_t cs;          /**< Index of the current case in the suite. */
    uint32_t phase;       /**< Phase of the current case (0 on its first execution). */
    uint32_t pass;        /**< Cases passed in the run. */
    uint32_t fail;        /**< Cases failed in the run. */
    uint32_t blocked;     /**< Cases blocked in the run. */
    uint32_t s_pass;      /**< Cases passed in the current suite. */
    uint32_t s_fail;      /**< Cases failed in the current suite. */
    uint32_t s_blocked;   /**< Cases blocked in the current suite. */
    uint32_t boot_n;      /**< Boots since the run started. */
    uint32_t flags;       /**< TT_F_* flags and the unplanned-reset count. */
} tt_pstate_t;

/** @brief Enables backup domain access. Call once per boot, before any other persist call. */
void tt_persist_init(void);
/** @brief true if the backup registers hold a valid campaign state (magic present). */
bool tt_persist_valid(void);
/** @brief Reads the campaign state. @param s Destination. */
void tt_persist_load(tt_pstate_t *s);
/** @brief Writes the campaign state and the magic. @param s Source. */
void tt_persist_store(const tt_pstate_t *s);
/** @brief Number of unplanned resets stored in @p flags. */
uint32_t tt_pstate_unplanned(const tt_pstate_t *s);

/* ---- Suite registry ---- */

/** @brief Number of suites compiled into the image. */
unsigned tt_registry_count(void);
/** @brief Suite @p i of the image, or NULL. */
const tt_suite_t *tt_registry_get(unsigned i);
/** @brief Comma-separated list of the suite names compiled in (for TT:BEGIN). */
const char *tt_registry_names(void);

/* ---- Tasks ---- */

/** @brief Creates the queues and semaphores of the job runners; call once before the scheduler starts. @return true on success. */
bool tt_tasks_init(void);
/**
 * @brief Runs @p fn in the worker task (runner context) and waits for it.
 * @param fn         Function to run.
 * @param arg        Argument.
 * @param timeout_ms Time limit.
 * @return true if it returned in time. Called by the supervisor only.
 */
bool tt_run_in_worker(tt_job_fn_t fn, void *arg, uint32_t timeout_ms);
/** @brief Smallest free stack of the worker task ever, in words. */
uint32_t tt_worker_stack_free_min(void);
/** @brief Smallest free stack of the OBC role task ever, in words, or 0 if it was never created. */
uint32_t tt_obc_stack_free_min(void);

/* ---- Flash helpers ---- */

/** @brief Spy and simulation state reset (called at boot). */
void tt_wraps_boot_init(void);

#ifdef __cplusplus
}
#endif

#endif /* INC_TARGET_TEST_TT_INTERNAL_H_ */

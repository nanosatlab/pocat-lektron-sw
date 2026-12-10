/**
 * @file target_test.h
 * @brief Public interface of the on-target test image (NOT flight software).
 *
 * @details
 * The target-test image is built with `./build.sh --target-test`
 * (CMake option `POCAT_TARGET_TEST`). Instead of the OBC task, `main()` starts
 * the test campaign: a supervisor task runs the suites selected with
 * `POCAT_TT_SUITES` on the real STM32L476, rebooting the board between cases
 * where the standard asks for isolation, and reports every result as a text
 * line on two serial ports at the same time:
 * - UART4 (PC10/PC11), the normal debug console used by `printf`;
 * - USART2 (PA2/PA3), which the Nucleo ST-LINK exposes as a virtual COM port.
 *
 * Suites and checks are written against tt_harness.h. The test standard
 * (TS-1 to TS-14) is in docs/testing/on-target.md; the call flow and the role
 * of every file are in docs/testing/on-target-code.md.
 *
 * ### Output protocol (TS-11; every line ends with "\r\n")
 * | Line | Meaning |
 * |------|---------|
 * | `TT:BEGIN image=target-test tag=<t> run=<id> boot=<n> reset=<cause> sysclk_hz=<n> tick_hz=<n> suites=<list> resume=<suite>.<case>.<phase>\|start` | Start of every boot of the image. |
 * | `TT:SUITE <s> BEGIN cases=<n> regions=<list>` / `TT:SUITE <s> END pass=<n> fail=<n> blocked=<n>` | Suite delimiters. |
 * | `TT:CASE <s>.<c> PASS\|FAIL\|BLOCKED ms=<n> req=<..> twin=<..> inj=<..> [kb=<..>] [k=v ...] [chk=<name> exp=<v> act=<v>]` | One case result. |
 * | `TT:REBOOT next=<s>.<c>.<phase> reason=isolation\|phase` | Planned reboot (the next TT:BEGIN is expected). |
 * | `TT:INFO <text>` / `TT:WARN <text>` / `TT:FATAL <text>` | Information, warning, unrecoverable problem. |
 * | `TT:END pass=<n> fail=<n> blocked=<n> unplanned_resets=<n> result=PASS\|FAIL` | End of the campaign. |
 * | `TT:SUMMARY pass=<n> fail=<n> blocked=<n> unplanned_resets=<n> result=PASS\|FAIL` | Repeated every 5 s after END. |
 *
 * @warning Bench use only. Compiled only when `POCAT_TARGET_TEST` is defined; the flight build contains no symbol from it.
 */

#ifndef INC_TARGET_TEST_TARGET_TEST_H_
#define INC_TARGET_TEST_TARGET_TEST_H_

#include <stdint.h>
#include <stdbool.h>
#include "FreeRTOS.h"
#include "task.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Brings up the test console, decides whether this boot starts a run or continues one, and creates the supervisor task.
 * @details Called from `main()` instead of creating the OBC task, after the
 * clock, peripherals and `log_init()` are done. Does not start the scheduler.
 * Reads the reset cause, starts USART2, reads the campaign state from the RTC
 * backup registers and runs the current case's pre-scheduler hook, if any.
 */
void target_test_start(void);

/**
 * @brief Prints an informational line (`TT:INFO ...`); it never affects a result.
 * @param fmt printf-style format.
 * @param ... Arguments of @p fmt.
 */
void tt_info(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/**
 * @brief Refreshes the independent watchdog (IWDG).
 * @details The image has no OBC task to refresh it, so the supervisor and
 * long waits call this. Timeout about 32 s.
 */
void tt_kick(void);

/**
 * @brief Reads the free-running microsecond counter (TIM5).
 * @return Counter in microseconds; subtract two readings (unsigned) for an elapsed time; wraps after about 71 min.
 */
uint32_t tt_now_us(void);

/**
 * @brief Slot that holds the handle `main_get_obc_handle()` returns (defined in main.c, test image only).
 * @return Pointer to `obc_task_handle`; the harness writes the handle of its OBC role task through it.
 */
TaskHandle_t *main_tt_obc_handle_slot(void);

#ifdef __cplusplus
}
#endif

#endif /* INC_TARGET_TEST_TARGET_TEST_H_ */

/**
 * @file target_test.h
 * @brief Interface of the on-target self-test image (NOT flight software).
 *
 * @details
 * The target-test image is built with `./build.sh --target-test`
 * (CMake option `POCAT_TARGET_TEST`). Instead of the OBC task, `main()` starts
 * one test task that runs the test suites on the real STM32L476 and reports
 * the results as text lines over two serial ports at the same time:
 * - UART4 (PC10/PC11), the normal debug console used by `printf`;
 * - USART2 (PA2/PA3), which the Nucleo ST-LINK exposes as a virtual COM port,
 *   so a PC can capture the output with only the USB cable.
 *
 * Why test on the target: the host test suites run on a 64-bit PC with
 * AddressSanitizer. Layout, stack size, compiler flags (arm-none-eabi-gcc
 * -Og) and timing differ on the satellite, so a few critical checks are
 * repeated on the real hardware.
 *
 * ### Output protocol (all lines end with "\r\n")
 * | Line | Meaning |
 * |------|---------|
 * | `TT:BEGIN image=target-test tag=<tag> reset=<cause> sysclk_hz=<n> tick_hz=<n>` | Start of a run. A second BEGIN before END means the board reset in the middle of the run. |
 * | `TT:CASE <suite>.<name> PASS\|FAIL [k=v ...]` | Result of one test case, with optional key=value details. |
 * | `TT:INFO <text>` | Extra information (timings, stack and heap use). Never affects the result. |
 * | `TT:WARN <text>` | Something worth a look that is not a failure (for example little free stack). |
 * | `TT:END pass=<N> fail=<M> result=PASS\|FAIL` | End of the run. `result=PASS` only if `fail=0`. |
 * | `TT:SUMMARY pass=<N> fail=<M> result=PASS\|FAIL` | Repeated every 5 s after END so a late capture still sees the result. |
 * | `TT:FATAL <text>` | The image cannot continue (task not created, stack overflow). |
 *
 * @warning This code is for bench testing only. It must never be part of the
 *          flight image: it is compiled only when `POCAT_TARGET_TEST` is
 *          defined, and the flight build contains no symbol from it.
 */

#ifndef INC_TARGET_TEST_TARGET_TEST_H_
#define INC_TARGET_TEST_TARGET_TEST_H_

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Brings up the test console and creates the test task.
 * @details Called from `main()` instead of creating the OBC task, after the
 * clock, peripherals and `log_init()` are done. It reads the reset cause,
 * starts USART2 for the ST-LINK virtual COM port and creates the task that
 * runs every suite. It does not start the scheduler; `main()` does that.
 * On failure to create the task it prints `TT:FATAL task_create_failed`.
 */
void target_test_start(void);

/**
 * @brief Reports the result of one test case.
 * @param suite      Suite name, no spaces (for example "frame_kb1").
 * @param name       Case name, no spaces.
 * @param pass       true if the case passed.
 * @param detail_fmt printf-style `key=value` details appended to the line, or NULL for none.
 * @param ...        Arguments of @p detail_fmt.
 * @details Prints one `TT:CASE <suite>.<name> PASS|FAIL [details]` line and
 * counts the result for the final `TT:END` line.
 */
void tt_case(const char *suite, const char *name, bool pass, const char *detail_fmt, ...)
    __attribute__((format(printf, 4, 5)));

/**
 * @brief Prints an informational line (`TT:INFO ...`), which does not count as a result.
 * @param fmt printf-style format.
 * @param ... Arguments of @p fmt.
 */
void tt_info(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/**
 * @brief Refreshes the independent watchdog (IWDG).
 * @details The image has no OBC task, which normally refreshes the watchdog,
 * so long loops in the suites call this to avoid a reset (timeout about 32 s).
 */
void tt_kick(void);

/**
 * @brief Reads the free-running microsecond counter (TIM5).
 * @return Counter value in microseconds. Subtract two readings (unsigned) to
 *         get an elapsed time; it wraps after about 71 minutes.
 */
uint32_t tt_now_us(void);

/**
 * @brief Runs the KB-1 frame codec suite ("frame_kb1", 12 cases).
 * @details Defined in target_test_frame.c. It checks that `air_decode()` never
 * writes past `AirFrame_t` for any LEN value, using canary bytes placed right
 * after the decoded frame. All its buffers are locals, so they live on the
 * stack of the calling task. Reports through `tt_case()` and `tt_info()`.
 */
void tt_suite_frame_kb1(void);

#ifdef __cplusplus
}
#endif

#endif /* INC_TARGET_TEST_TARGET_TEST_H_ */

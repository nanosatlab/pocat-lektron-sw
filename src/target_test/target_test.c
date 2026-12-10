/**
 * @file target_test.c
 * @brief On-target test campaign: console, boot decision, supervisor task and reporting (NOT flight software).
 *
 * @details
 * Compiled only with `./build.sh --target-test` (CMake option `POCAT_TARGET_TEST`); this
 * directory is deliberately outside the source globs of CMakeLists.txt so it can never end up
 * in the flight image.
 *
 * What this file does:
 * - starts USART2 (PA2/PA3, the Nucleo ST-LINK virtual COM port) at 115200 8N1, and starts it
 *   again if the system clock changed (UART4 is started by `periph_init_for_freq()`);
 * - prints every `TT:` line on both ports, one line at a time (a mutex once the scheduler runs);
 * - decides at boot (before the scheduler) whether this boot starts a new run or continues the
 *   campaign stored in the RTC backup registers (target_test_persist.c), including a case that
 *   was running when the board reset (TS-7: FAIL reason=reset_<cause>);
 * - runs the supervisor task: for each case it runs the case in the worker or OBC role task,
 *   waits with a timeout (kicking the IWDG), prints `TT:CASE`, keeps the counters, erases the
 *   suite regions before and after the suite (TS-13) and reboots the board for isolation (TS-5);
 * - replaces the weak `vApplicationStackOverflowHook` with one that reports `TT:FATAL stack_overflow`
 *   without using printf.
 *
 * Call flow from `target_test_start()` to `TT:END`, and the role of every harness and suite
 * file: docs/testing/on-target-code.md.
 *
 * The clock is the boot clock (2 MHz, `freq_for_state(OBC_STATE_INIT)`), so timings are those of
 * the slowest clock the satellite uses.
 */

#ifndef POCAT_TARGET_TEST
#error "target_test.c is only for the on-target test image: build with ./build.sh --target-test"
#endif

#include "target_test.h"
#include "tt_internal.h"
#include "stm32l4xx_hal.h"
#include "periph.h"
#include "obc.h"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/** @brief Label printed in TT:BEGIN to tell images apart; set with `POCAT_TT_TAG=... ./build.sh --target-test`. */
#ifndef POCAT_TT_TAG
#define POCAT_TT_TAG "local"
#endif

/** @brief Size of the buffer that holds one output line, including "\r\n". */
#define TT_LINE_MAX 320u

/** @brief Time between TT:SUMMARY lines once the campaign is over. */
#define TT_SUMMARY_PERIOD_MS 5000u

/** @brief Stack of the supervisor task, in words. */
#define TT_SUPERVISOR_STACK 768u

/** @brief Priority of the supervisor task: above every task of the image so it can always time a case out. */
#define TT_SUPERVISOR_PRIORITY 7u

/**
 * @brief Project debug `_write()` (log.c): sends bytes through UART4.
 * @param file Ignored.
 * @param ptr  Bytes to send.
 * @param len  Number of bytes.
 * @return @p len.
 * @details Declared here instead of including unistd.h, which the bare-metal toolchain does not provide.
 */
int _write(int file, char *ptr, int len);

/** @brief USART2 handle for the ST-LINK virtual COM port. */
static UART_HandleTypeDef s_vcp_uart;
/** @brief true once USART2 started correctly; if false only UART4 is used. */
static bool s_vcp_ok;
/** @brief System clock (Hz) USART2 was configured for; a different value means the baud rate is wrong. */
static uint32_t s_vcp_clk;
/** @brief Mutex that keeps two lines from mixing; created before the scheduler. */
static SemaphoreHandle_t s_line_mutex;
/** @brief Text with the reset cause read at boot. */
static const char *s_reset_cause = "OTHER";
/** @brief Campaign state of this boot (loaded at boot, stored after every change). */
static tt_pstate_t s_ps;
/** @brief true if this boot continues a run, false if it started a new one. */
static bool s_resumed;
/** @brief The reset cause that hit the case that was running, if any (decided at boot); NULL if none. */
static const char *s_reset_victim_cause;

/**
 * @brief Starts USART2 on PA2 (TX) / PA3 (RX) for the ST-LINK virtual COM port.
 * @details Same line settings as UART4 (115200 8N1). `HAL_UART_MspInit()` of
 * the project only knows UART4, so the clock and pins are set here. If the
 * HAL init fails, `s_vcp_ok` stays false and output goes only to UART4.
 */
static void tt_vcp_init(void)
{
    __HAL_RCC_USART2_CLK_ENABLE();
    __HAL_RCC_GPIOA_CLK_ENABLE();

    GPIO_InitTypeDef gpio = {0};
    gpio.Pin       = GPIO_PIN_2 | GPIO_PIN_3;
    gpio.Mode      = GPIO_MODE_AF_PP;
    gpio.Pull      = GPIO_NOPULL;
    gpio.Speed     = GPIO_SPEED_FREQ_VERY_HIGH;
    gpio.Alternate = GPIO_AF7_USART2;
    HAL_GPIO_Init(GPIOA, &gpio);

    s_vcp_uart.Instance                    = USART2;
    s_vcp_uart.Init.BaudRate               = 115200;
    s_vcp_uart.Init.WordLength             = UART_WORDLENGTH_8B;
    s_vcp_uart.Init.StopBits               = UART_STOPBITS_1;
    s_vcp_uart.Init.Parity                 = UART_PARITY_NONE;
    s_vcp_uart.Init.Mode                   = UART_MODE_TX_RX;
    s_vcp_uart.Init.HwFlowCtl              = UART_HWCONTROL_NONE;
    s_vcp_uart.Init.OverSampling           = UART_OVERSAMPLING_16;
    s_vcp_uart.Init.OneBitSampling         = UART_ONE_BIT_SAMPLE_DISABLE;
    s_vcp_uart.AdvancedInit.AdvFeatureInit = UART_ADVFEATURE_NO_INIT;
    s_vcp_ok  = (HAL_UART_Init(&s_vcp_uart) == HAL_OK);
    s_vcp_clk = SystemCoreClock;
}

/**
 * @brief Formats one `TT:` line and sends it to UART4 and, if available, to the ST-LINK port.
 * @param prefix Text put before the formatted message.
 * @param fmt    printf-style format of the message.
 * @param ap     Arguments of @p fmt.
 * @details Cuts the line to fit TT_LINE_MAX (always ending in "\r\n"). Takes
 * the line mutex while the scheduler runs, and starts USART2 again first if
 * the system clock changed since it was configured.
 */
static void tt_emit(const char *prefix, const char *fmt, va_list ap)
{
    char line[TT_LINE_MAX];
    int n = snprintf(line, sizeof(line) - 2u, "%s", prefix);
    if (n < 0) { n = 0; }
    if ((unsigned)n < sizeof(line) - 2u) {
        int m = vsnprintf(line + n, sizeof(line) - 2u - (unsigned)n, fmt, ap);
        if (m > 0) {
            n += m;
            if ((unsigned)n > sizeof(line) - 3u) { n = (int)(sizeof(line) - 3u); }
        }
    }
    line[n++] = '\r';
    line[n++] = '\n';

    bool locked = false;
    if (s_line_mutex != NULL && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING) {
        locked = (xSemaphoreTake(s_line_mutex, portMAX_DELAY) == pdTRUE);
    }
    if (s_vcp_ok && s_vcp_clk != SystemCoreClock) {
        tt_vcp_init();
    }
    (void)_write(1, line, n);
    if (s_vcp_ok) {
        (void)HAL_UART_Transmit(&s_vcp_uart, (uint8_t *)line, (uint16_t)n, 1000);
    }
    if (locked) {
        (void)xSemaphoreGive(s_line_mutex);
    }
}

void tt_line(const char *prefix, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    tt_emit(prefix, fmt, ap);
    va_end(ap);
}

void tt_info(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    tt_emit("TT:INFO ", fmt, ap);
    va_end(ap);
}

void tt_kick(void)
{
    (void)HAL_IWDG_Refresh(&hiwdg);
}

uint32_t tt_now_us(void)
{
    return __HAL_TIM_GET_COUNTER(&htim5);
}

void tt_wait_ms(uint32_t ms)
{
    uint32_t waited = 0;
    uint32_t since_info = 0;
    while (waited < ms) {
        uint32_t step = (ms - waited > 1000u) ? 1000u : (ms - waited);
        vTaskDelay(pdMS_TO_TICKS(step));
        waited += step;
        since_info += step;
        tt_kick();
        if (since_info >= 10000u) {
            tt_info("wait %lu/%lu ms", (unsigned long)waited, (unsigned long)ms);
            since_info = 0;
        }
    }
}

/**
 * @brief Reads why the MCU reset and clears the flags.
 * @return Short text: "IWDG", "WWDG", "SOFT", "POR/BOR", "PIN" or "OTHER".
 * @details Checked in this order because several flags can be set at once after a power-on.
 * Clearing is done here, only in the test image, so the next reset shows its own cause.
 */
static const char *tt_read_reset_cause(void)
{
    const char *cause = "OTHER";
    if      (__HAL_RCC_GET_FLAG(RCC_FLAG_IWDGRST)) { cause = "IWDG"; }
    else if (__HAL_RCC_GET_FLAG(RCC_FLAG_WWDGRST)) { cause = "WWDG"; }
    else if (__HAL_RCC_GET_FLAG(RCC_FLAG_SFTRST))  { cause = "SOFT"; }
    else if (__HAL_RCC_GET_FLAG(RCC_FLAG_BORRST))  { cause = "POR/BOR"; }
    else if (__HAL_RCC_GET_FLAG(RCC_FLAG_PINRST))  { cause = "PIN"; }
    __HAL_RCC_CLEAR_RESET_FLAGS();
    return cause;
}

const char *tt_reset_cause_text(void)
{
    return s_reset_cause;
}

uint32_t tt_phase(void)
{
    return s_ps.phase;
}

/**
 * @brief Moves the stored position to the next case, and to the next suite after the last case of a suite.
 * @param ps State to advance.
 */
static void advance_position(tt_pstate_t *ps)
{
    const tt_suite_t *s = tt_registry_get(ps->suite);
    ps->phase = 0;
    ps->cs++;
    if (s != NULL && ps->cs >= s->n) {
        ps->cs = 0;
        ps->suite++;
    }
}

/**
 * @brief Counts a case result in the run and suite counters.
 * @param ps  State to update.
 * @param res Result to count.
 */
static void count_result(tt_pstate_t *ps, tt_result_t res)
{
    if (res == TT_PASS)         { ps->pass++;    ps->s_pass++; }
    else if (res == TT_FAIL)    { ps->fail++;    ps->s_fail++; }
    else                        { ps->blocked++; ps->s_blocked++; }
}

/**
 * @brief Stores the state, prints TT:REBOOT and resets the board. Does not return.
 * @param reason "isolation" or "phase".
 */
static void do_reboot(const char *reason) __attribute__((noreturn));
static void do_reboot(const char *reason)
{
    const tt_suite_t *s = tt_registry_get(s_ps.suite);
    s_ps.flags &= ~TT_F_IN_PROGRESS;
    tt_persist_store(&s_ps);
    tt_line("TT:REBOOT ", "next=%s.%u.%lu reason=%s", s != NULL ? s->name : "end",
            (unsigned)s_ps.cs, (unsigned long)s_ps.phase, reason);
    HAL_Delay(50);
    NVIC_SystemReset();
    for (;;) { }
}

void tt_reboot_to_phase(uint32_t phase)
{
    s_ps.phase = phase;
    do_reboot("phase");
}

/**
 * @brief Arguments of a case run: what the job functions need.
 */
typedef struct {
    const tt_case_t *cs;       /**< The case. */
    tt_case_ctx_t   *ctx;      /**< Its state. */
} case_job_t;

/**
 * @brief Job body: runs the case function.
 * @param arg A case_job_t.
 */
static void case_job(void *arg)
{
    case_job_t *j = (case_job_t *)arg;
    j->cs->fn(j->ctx);
}

/**
 * @brief Runs one case, prints its TT:CASE line and updates the counters.
 * @param s Suite of the case.
 * @param cs The case.
 * @return true if the board must reboot afterwards (a timeout left a task stuck).
 */
static bool run_case(const tt_suite_t *s, const tt_case_t *cs)
{
    tt_case_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.result = TT_PASS;
    case_job_t job = { cs, &ctx };
    uint32_t to = (cs->timeout_ms != 0u) ? cs->timeout_ms : TT_DEFAULT_TIMEOUT_MS;

    if (s_ps.phase == 0u) {
        for (unsigned i = 0; i < TT_SCRATCH_COUNT; i++) { tt_scratch_set(i, 0u); }
    }
    s_ps.flags |= TT_F_IN_PROGRESS;
    tt_persist_store(&s_ps);

    TickType_t t0 = xTaskGetTickCount();
    bool done;
    if (cs->ctx == TT_CTX_OBC) {
        done = tt_run_as_obc(case_job, &job, to);
    } else {
        done = tt_run_in_worker(case_job, &job, to);
    }
    unsigned long ms = (unsigned long)((xTaskGetTickCount() - t0) * 1000u / configTICK_RATE_HZ);
    if (!done) {
        ctx.result = TT_FAIL;
        snprintf(ctx.chk, sizeof(ctx.chk), "reason=timeout limit_ms=%lu", (unsigned long)to);
    }

    static const char *const names[] = { "PASS", "FAIL", "BLOCKED" };
    uint32_t stk = (cs->ctx == TT_CTX_OBC) ? tt_obc_stack_free_min() : tt_worker_stack_free_min();
    tt_line("TT:CASE ", "%s.%s %s ms=%lu req=%s twin=%s inj=%s%s%s heap_min=%lu stk_min=%lu%s%s%s%s",
            s->name, cs->name, names[ctx.result], ms, cs->req, cs->twin, cs->inj,
            cs->kb != NULL ? " kb=" : "", cs->kb != NULL ? cs->kb : "",
            (unsigned long)xPortGetMinimumEverFreeHeapSize(), (unsigned long)stk,
            ctx.note[0] ? " " : "", ctx.note, ctx.chk[0] ? " " : "", ctx.chk);

    s_ps.flags &= ~TT_F_IN_PROGRESS;
    count_result(&s_ps, ctx.result);
    return !done;
}

/**
 * @brief Prints the end of a suite and erases its regions (TS-5, TS-13).
 * @param s Suite that just ended.
 */
static void end_suite(const tt_suite_t *s)
{
    if (s->regions != 0u && !tt_erase_regions(s->regions)) {
        tt_line("TT:WARN ", "suite=%s erase_after_failed", s->name);
    }
    if (s->host_only != 0u) {
        tt_info("%s host_only=%u", s->name, s->host_only);
    }
    tt_line("TT:SUITE ", "%s END pass=%lu fail=%lu blocked=%lu", s->name,
            (unsigned long)s_ps.s_pass, (unsigned long)s_ps.s_fail, (unsigned long)s_ps.s_blocked);
}

/**
 * @brief Prints the TT:BEGIN line of this boot.
 */
static void print_begin(void)
{
    const tt_suite_t *s = tt_registry_get(s_ps.suite);
    char resume[48];
    if (s_resumed && s != NULL) {
        snprintf(resume, sizeof(resume), "%s.%s.%lu", s->name, s->cases[s_ps.cs].name, (unsigned long)s_ps.phase);
    } else {
        snprintf(resume, sizeof(resume), "start");
    }
    tt_line("TT:BEGIN ", "image=target-test tag=%s run=%lu boot=%lu reset=%s sysclk_hz=%lu tick_hz=%lu suites=%s resume=%s",
            POCAT_TT_TAG, (unsigned long)s_ps.run_id, (unsigned long)s_ps.boot_n, s_reset_cause,
            (unsigned long)SystemCoreClock, (unsigned long)configTICK_RATE_HZ, tt_registry_names(), resume);
}

/**
 * @brief Supervisor task: runs the campaign from the stored position to the end.
 * @param arg Unused.
 * @details After TT:END it keeps refreshing the watchdog and prints TT:SUMMARY every
 * TT_SUMMARY_PERIOD_MS; a reset (RESET button) starts a new run.
 */
static void supervisor_task(void *arg)
{
    (void)arg;
    print_begin();
    if (s_reset_victim_cause != NULL) {
        /* The previous boot ended in the middle of a case: its result is FAIL (TS-7). */
        const tt_suite_t *vs = tt_registry_get(s_ps.suite);
        tt_line("TT:CASE ", "%s.%s FAIL ms=0 req=%s twin=%s inj=%s%s%s reason=reset_%s",
                vs->name, vs->cases[s_ps.cs].name, vs->cases[s_ps.cs].req, vs->cases[s_ps.cs].twin,
                vs->cases[s_ps.cs].inj, vs->cases[s_ps.cs].kb ? " kb=" : "",
                vs->cases[s_ps.cs].kb ? vs->cases[s_ps.cs].kb : "", s_reset_victim_cause);
        count_result(&s_ps, TT_FAIL);
        s_ps.flags += (1u << TT_F_UNPLANNED_SHIFT);
        advance_position(&s_ps);
        if (s_ps.cs == 0u) { end_suite(vs); }
        tt_persist_store(&s_ps);
    }

    for (;;) {
        const tt_suite_t *s = tt_registry_get(s_ps.suite);
        if (s == NULL) { break; }
        if (s_ps.cs == 0u && s_ps.phase == 0u) {
            s_ps.s_pass = s_ps.s_fail = s_ps.s_blocked = 0;
            tt_line("TT:SUITE ", "%s BEGIN cases=%u regions=0x%lX", s->name, s->n, (unsigned long)s->regions);
            if (s->regions != 0u && !tt_erase_regions(s->regions)) {
                tt_line("TT:WARN ", "suite=%s erase_before_failed", s->name);
            }
        }
        bool stuck = run_case(s, &s->cases[s_ps.cs]);
        advance_position(&s_ps);
        bool suite_over = (s_ps.cs == 0u);
        if (suite_over) { end_suite(s); }
        tt_persist_store(&s_ps);

        const tt_suite_t *next = tt_registry_get(s_ps.suite);
        if (next == NULL) { break; }
        if (stuck || suite_over || next->boot_per_case) {
            do_reboot("isolation");
        }
    }

    s_ps.flags |= TT_F_DONE;
    tt_persist_store(&s_ps);
    const char *verdict = (s_ps.fail == 0u && s_ps.blocked == 0u && tt_pstate_unplanned(&s_ps) == 0u) ? "PASS" : "FAIL";
    tt_line("TT:END ", "pass=%lu fail=%lu blocked=%lu unplanned_resets=%lu result=%s",
            (unsigned long)s_ps.pass, (unsigned long)s_ps.fail, (unsigned long)s_ps.blocked,
            (unsigned long)tt_pstate_unplanned(&s_ps), verdict);
    tt_info("stack_free_min_words worker=%lu obc=%lu heap_free_bytes=%lu heap_min_bytes=%lu",
            (unsigned long)tt_worker_stack_free_min(), (unsigned long)tt_obc_stack_free_min(),
            (unsigned long)xPortGetFreeHeapSize(), (unsigned long)xPortGetMinimumEverFreeHeapSize());

    for (;;) {
        tt_kick();
        vTaskDelay(pdMS_TO_TICKS(TT_SUMMARY_PERIOD_MS));
        tt_line("TT:SUMMARY ", "pass=%lu fail=%lu blocked=%lu unplanned_resets=%lu result=%s (press RESET to rerun)",
                (unsigned long)s_ps.pass, (unsigned long)s_ps.fail, (unsigned long)s_ps.blocked,
                (unsigned long)tt_pstate_unplanned(&s_ps), verdict);
    }
}

void target_test_start(void)
{
    const char *cause = tt_read_reset_cause();
    s_reset_cause = cause;
    s_line_mutex = xSemaphoreCreateMutex();
    tt_vcp_init();
    tt_persist_init();
    tt_wraps_boot_init();
    tt_info("TARGET TEST IMAGE - not flight software");

    /* Boot decision (before the scheduler): continue the campaign or start a new run. */
    bool power_or_pin = (strcmp(cause, "POR/BOR") == 0) || (strcmp(cause, "PIN") == 0);
    bool valid = tt_persist_valid();
    if (valid) { tt_persist_load(&s_ps); }
    if (!valid || power_or_pin || (s_ps.flags & TT_F_DONE) != 0u || tt_registry_get(s_ps.suite) == NULL) {
        uint32_t prev_run = valid ? s_ps.run_id : 0u;
        memset(&s_ps, 0, sizeof(s_ps));
        s_ps.run_id = prev_run + 1u;
        s_resumed = false;
    } else {
        s_resumed = true;
        if ((s_ps.flags & TT_F_IN_PROGRESS) != 0u) {
            s_reset_victim_cause = cause;          /* the case that was running is FAIL, reported by the supervisor */
            s_ps.flags &= ~TT_F_IN_PROGRESS;
        }
    }
    s_ps.boot_n++;
    tt_persist_store(&s_ps);

    const tt_suite_t *s = tt_registry_get(s_ps.suite);
    if (s != NULL && s_reset_victim_cause == NULL && s->cases[s_ps.cs].pre_scheduler != NULL) {
        s->cases[s_ps.cs].pre_scheduler(s_ps.phase);
    }

    if (!tt_tasks_init() ||
        xTaskCreate(supervisor_task, "TTSUP", TT_SUPERVISOR_STACK, NULL, TT_SUPERVISOR_PRIORITY, NULL) != pdPASS) {
        tt_line("TT:FATAL ", "task_create_failed");
    }
}

/**
 * @brief Sends a raw string on UART4 and the virtual COM port, with no mutex and no printf.
 * @param s Text to send (NUL-terminated).
 * @details Used only by the stack overflow hook, which runs from the PendSV
 * handler where blocking calls are not allowed.
 */
static void tt_raw_out(const char *s)
{
    uint16_t n = (uint16_t)strlen(s);
    (void)HAL_UART_Transmit(&huart4, (uint8_t *)s, n, 1000);
    if (s_vcp_ok) {
        (void)HAL_UART_Transmit(&s_vcp_uart, (uint8_t *)s, n, 1000);
    }
}

/**
 * @brief FreeRTOS stack overflow hook for the test image (replaces the weak default).
 * @param xTask      Task that overflowed (unused).
 * @param pcTaskName Name of that task.
 * @details Prints `TT:FATAL stack_overflow task=<name>` with fixed-size string
 * operations only, then disables interrupts and spins until the IWDG resets
 * the board (recorded at the next boot as an unplanned reset of the running case).
 */
void vApplicationStackOverflowHook(TaskHandle_t xTask, char *pcTaskName)
{
    (void)xTask;
    char msg[64] = "TT:FATAL stack_overflow task=";
    size_t used = strlen(msg);
    strncat(msg, pcTaskName != NULL ? pcTaskName : "?", sizeof(msg) - used - 3u);
    strncat(msg, "\r\n", sizeof(msg) - strlen(msg) - 1u);
    tt_raw_out(msg);
    taskDISABLE_INTERRUPTS();
    for (;;) { }
}

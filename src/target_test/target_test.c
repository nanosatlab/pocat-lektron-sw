/**
 * @file target_test.c
 * @brief On-target self-test image: console, test task and reporting (NOT flight software).
 *
 * @details
 * Compiled only with `./build.sh --target-test` (CMake option
 * `POCAT_TARGET_TEST`); this directory is deliberately outside the source
 * globs of CMakeLists.txt so it can never end up in the flight image.
 *
 * What this file does:
 * - starts USART2 (PA2/PA3, the Nucleo ST-LINK virtual COM port) at 115200 8N1;
 *   UART4 is already started by `periph_init_for_freq()`;
 * - prints every `TT:` line on both ports (protocol in target_test.h);
 * - runs the suites in a FreeRTOS task with the same stack size and priority
 *   as the transceiver task, because the bug classes under test (stack
 *   overflow) depend on the real stack of that task;
 * - refreshes the IWDG, since the OBC task that normally does it does not run;
 * - replaces the weak `vApplicationStackOverflowHook` with one that reports
 *   `TT:FATAL stack_overflow` without using printf.
 *
 * The clock is the boot clock (2 MHz, `freq_for_state(OBC_STATE_INIT)`), so
 * timings are those of the slowest clock the satellite uses.
 */

#ifndef POCAT_TARGET_TEST
#error "target_test.c is only for the on-target test image: build with ./build.sh --target-test"
#endif

#include "target_test.h"
#include "stm32l4xx_hal.h"
#include "periph.h"
#include "obc.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/** @brief Label printed in TT:BEGIN to tell images apart; set with `POCAT_TT_TAG=... ./build.sh --target-test`. */
#ifndef POCAT_TT_TAG
#define POCAT_TT_TAG "local"
#endif

/** @brief Size of the buffer that holds one output line, including "\r\n". */
#define TT_LINE_MAX 192u

/** @brief Seconds-scale pause between TT:SUMMARY lines once the run is over. */
#define TT_SUMMARY_PERIOD_MS 5000u

/** @brief Warn if the task has fewer than this many free stack words at the end of the run. */
#define TT_STACK_WARN_WORDS 128u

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
/** @brief Number of cases that passed so far. */
static unsigned s_pass;
/** @brief Number of cases that failed so far. */
static unsigned s_fail;
/** @brief Text with the reset cause read at boot (see tt_reset_cause()). */
static const char *s_reset_cause = "OTHER";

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
    s_vcp_ok = (HAL_UART_Init(&s_vcp_uart) == HAL_OK);
}

/**
 * @brief Formats one `TT:` line and sends it to UART4 and, if available, to the ST-LINK port.
 * @param prefix Text put before the formatted message (for example "TT:INFO ").
 * @param fmt    printf-style format of the message.
 * @param ap     Arguments of @p fmt.
 * @details The line is cut to TT_LINE_MAX - 3 characters if it is longer, and
 * always ends in "\r\n". UART4 goes through `_write()` (project mutex); the
 * virtual COM port is written directly, which is safe because only the test
 * task calls this (the overflow hook has its own path).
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

    (void)_write(1, line, n);
    if (s_vcp_ok) {
        (void)HAL_UART_Transmit(&s_vcp_uart, (uint8_t *)line, (uint16_t)n, 1000);
    }
}

/**
 * @brief Prints a line with a fixed prefix and a printf-style message.
 * @param prefix Text put before the message.
 * @param fmt    printf-style format.
 * @param ...    Arguments of @p fmt.
 */
static void tt_line(const char *prefix, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void tt_line(const char *prefix, const char *fmt, ...)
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

void tt_case(const char *suite, const char *name, bool pass, const char *detail_fmt, ...)
{
    char head[96];
    (void)snprintf(head, sizeof(head), "TT:CASE %s.%s %s", suite, name, pass ? "PASS" : "FAIL");
    if (pass) { s_pass++; } else { s_fail++; }

    if (detail_fmt == NULL) {
        tt_line(head, "%s", "");
        return;
    }
    char detail[TT_LINE_MAX - 96u];
    va_list ap;
    va_start(ap, detail_fmt);
    (void)vsnprintf(detail, sizeof(detail), detail_fmt, ap);
    va_end(ap);
    tt_line(head, " %s", detail);
}

void tt_kick(void)
{
    (void)HAL_IWDG_Refresh(&hiwdg);
}

uint32_t tt_now_us(void)
{
    return __HAL_TIM_GET_COUNTER(&htim5);
}

/**
 * @brief Reads why the MCU reset and clears the flags.
 * @return Short text: "IWDG", "WWDG", "SOFT", "POR/BOR", "PIN" or "OTHER".
 * @details Checked in this order because several flags can be set at once
 * after a power-on. Clearing is done here, only in the test image, so the
 * next reset shows its own cause.
 */
static const char *tt_reset_cause(void)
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

/**
 * @brief Test task: runs every suite once, prints the result, then repeats the summary forever.
 * @param arg Unused.
 * @details After TT:END it keeps refreshing the watchdog and prints
 * `TT:SUMMARY` every TT_SUMMARY_PERIOD_MS so a serial capture started late
 * still sees the result. A reset (RESET button) runs everything again.
 */
static void tt_task(void *arg)
{
    (void)arg;

    tt_line("TT:BEGIN ", "image=target-test tag=%s reset=%s sysclk_hz=%lu tick_hz=%lu",
            POCAT_TT_TAG, s_reset_cause,
            (unsigned long)SystemCoreClock, (unsigned long)configTICK_RATE_HZ);

    const TickType_t t0 = xTaskGetTickCount();

    tt_suite_frame_kb1();

    UBaseType_t free_words = uxTaskGetStackHighWaterMark(NULL);
    tt_info("stack_size_words=%u stack_free_min_words=%lu heap_free_bytes=%lu elapsed_ms=%lu",
            (unsigned)TRANSCEIVER_STACK_SIZE, (unsigned long)free_words,
            (unsigned long)xPortGetFreeHeapSize(),
            (unsigned long)((xTaskGetTickCount() - t0) * 1000u / configTICK_RATE_HZ));
    if (free_words < TT_STACK_WARN_WORDS) {
        tt_line("TT:WARN ", "stack_free_min_words=%lu is below %u", (unsigned long)free_words,
                (unsigned)TT_STACK_WARN_WORDS);
    }

    tt_line("TT:END ", "pass=%u fail=%u result=%s", s_pass, s_fail, (s_fail == 0u) ? "PASS" : "FAIL");

    for (;;) {
        tt_kick();
        vTaskDelay(pdMS_TO_TICKS(TT_SUMMARY_PERIOD_MS));
        tt_line("TT:SUMMARY ", "pass=%u fail=%u result=%s (press RESET to rerun)",
                s_pass, s_fail, (s_fail == 0u) ? "PASS" : "FAIL");
    }
}

void target_test_start(void)
{
    s_reset_cause = tt_reset_cause();
    tt_vcp_init();
    tt_info("TARGET TEST IMAGE - not flight software");

    if (xTaskCreate(tt_task, "TTEST", TRANSCEIVER_STACK_SIZE, NULL, TRANSCEIVER_PRIORITY, NULL) != pdPASS) {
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
 * @param xTask   Task that overflowed (unused).
 * @param pcTaskName Name of that task.
 * @details Prints `TT:FATAL stack_overflow task=<name>` with fixed-size string
 * operations only, then disables interrupts and spins until the IWDG resets
 * the board. The line is the sign that a stack too small for the suite (or a
 * real overflow such as KB-1) was detected.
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

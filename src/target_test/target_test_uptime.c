/**
 * @file target_test_uptime.c
 * @brief On-target suite "uptime": whole seconds since boot from the kernel tick counter (NOT flight software).
 *
 * @details
 * **Context.** Host twin: test/suites/test_uptime.c (2 tests). `uptime_get_s()` (src/utils/uptime.c)
 * is the real function, the kernel tick is the real 1 ms SysTick tick, and TIM5 (1 MHz) is used as an
 * independent time base.
 *
 * **Classes.** A: `uptime_counts_whole_seconds` (1 case). Pending (batch 2, not class C):
 * `uptime_continues_across_the_tick_wrap` needs its own image that starts the kernel tick near
 * 2^32 (`configINITIAL_TICK_COUNT`, FreeRTOS V11.2.0); it is not implemented in this batch.
 *
 * **Regions.** None. **Isolation.** One boot. **Injections.** None.
 */

#include "tt_harness.h"
#include "FreeRTOS.h"
#include "task.h"
#include "uptime.h"

/**
 * @brief Case "uptime_counts_whole_seconds": the uptime is the tick count in whole seconds, and it steps once per second.
 * @details
 * - Arrange: read the tick counter before and after one `uptime_get_s()` call; then poll `uptime_get_s()`
 *   until it changes (edge A), note TIM5, and poll again until it changes once more (edge B).
 * - Expected (hdr:uptime.h: "whole seconds since the scheduler started"; configTICK_RATE_HZ = 1000):
 *   (1) `ticks_before / 1000 <= uptime <= ticks_after / 1000` (no wrap this early after boot);
 *   (2) the time between two consecutive steps is 1,000,000 us. Tolerance 2,002 us: the polling sees
 *   each step with at most one 1 ms tick of error at each edge (2 x 1000 us), plus 2 us of TIM5
 *   resolution/conversion (TS-4). The kernel tick and TIM5 run from the same system clock, so there is no drift between them.
 * - Host twin: `test_uptime_counts_whole_seconds`.
 * @param c Case state.
 */
static void case_uptime_counts_whole_seconds(tt_case_ctx_t *c)
{
    uint32_t t_before = (uint32_t)xTaskGetTickCount();
    uint32_t up = uptime_get_s();
    uint32_t t_after = (uint32_t)xTaskGetTickCount();
    tt_check(c, up >= t_before / configTICK_RATE_HZ && up <= t_after / configTICK_RATE_HZ, "uptime_vs_ticks",
             "exp=%lu..%lu act=%lu", (unsigned long)(t_before / configTICK_RATE_HZ),
             (unsigned long)(t_after / configTICK_RATE_HZ), (unsigned long)up);

    uint32_t last = uptime_get_s();
    uint32_t edge_a = 0, edge_b = 0;
    bool have_a = false;
    uint32_t t_start = (uint32_t)xTaskGetTickCount();
    while ((uint32_t)xTaskGetTickCount() - t_start < 2500u) {
        uint32_t now_s = uptime_get_s();
        if (now_s != last) {
            if (!have_a) {
                edge_a = tt_now_us();
                have_a = true;
            } else {
                edge_b = tt_now_us();
                tt_check_eq_u32(c, "step_is_one_second", last + 1u, now_s);
                break;
            }
            last = now_s;
        }
        tt_kick();
    }
    if (!tt_check(c, edge_b != 0u, "two_edges_seen", "exp=2 edges within 2.5 s act=%u", have_a ? 1u : 0u)) {
        return;
    }
    uint32_t dt = edge_b - edge_a;
    tt_check_near_u32(c, "step_us", 1000000u, 2002u, dt);
    tt_note(c, "step_us=%lu", (unsigned long)dt);
}

/** @brief Case table of the suite. */
static const tt_case_t s_cases[] = {
    TT_CASE("uptime_counts_whole_seconds", case_uptime_counts_whole_seconds, TT_CTX_RUNNER, 9000, "hdr:uptime.h", "test_uptime_counts_whole_seconds", "none", NULL),
};

/** @brief The suite: one case; the tick-wrap case is pending for batch 2 (own image). */
const tt_suite_t tt_suite_uptime = { "uptime", 0u, false, s_cases, sizeof(s_cases) / sizeof(s_cases[0]), 0u };

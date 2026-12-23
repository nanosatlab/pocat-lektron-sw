/**
 * @file target_test_task_management.c
 * @brief On-target suite "task_management": the OBC task manager with the real kernel, the real task table and stub subsystem tasks (NOT flight software).
 *
 * @details
 * **Context.** Host twin: test/suites/test_task_management.c (21 tests). Here the real
 * `task_management.c`, `health.c`, FreeRTOS tasks, notifications and event groups are used. Most cases
 * run inside the OBC role task (`TT_CTX_OBC`, `obc_is_caller()` is true there); the seven subsystem
 * task bodies are the harness stubs (target_test_tasks.c) that behave like a real task's loop top:
 * `wait_for_notification()`, `tm_check_pause()`, `health_kick()`. A stub can be made unresponsive.
 *
 * **Classes (21 cases).**
 * - A (3): the caller is not the OBC task: `get_task_handle_null_before_creation`, `other_task_cannot_manage_tasks`,
 *   `other_task_cannot_run_the_health_check` (runner context; the last two arrange their tasks through the OBC role).
 * - B (14): OBC role + stubs (inj=stub / ctx).
 * - B[HEAP] (2): `create_failure_returns_pdFAIL`, `create_failure_when_event_group_fails_returns_pdFAIL`
 *   exhaust the real heap (inj=heap).
 * - B[SIM] (1): `reset_of_a_task_that_failed_to_restart_changes_nothing` makes xTaskCreate() fail once through a
 *   linker wrapper (inj=sim), because the freed memory of a deleted task makes a real re-creation failure impossible to force.
 * - B (1): `table_ack_bits_match_tm_bits` cannot read the static table; its board equivalent pauses and resumes each of
 *   the 7 rows alone, which times out (10 s) if a row's ACK bit is wrong.
 *
 * **Differences from the host tests (listed as weaker equivalents in docs/testing/on-target.md).** The static fields `paused`
 * and the ACK event group are not readable; paused state is observed through the health monitor's expected bits
 * (`health_get_expected()`), the documented effect of a pause, and through the handshake results. A restarted task
 * is recognised by the stub's start counter, not by a different handle (the heap may hand the same address back).
 *
 * **Regions.** None. **Isolation.** One boot per case (TS-5): the module state is static. **Known issue.**
 * `create_failure_returns_pdFAIL` expects `pdFAIL` as task_management.h says; the code forwards xTaskCreate's error
 * code (README:KI-9), so this case reports FAIL kb=KI-9 by design.
 */

#include "tt_harness.h"
#include "FreeRTOS.h"
#include "task.h"
#include "event_groups.h"
#include "task_management.h"
#include "notifications.h"
#include "events.h"
#include "health.h"
#include "obc.h"
#include "eps.h"
#include "comms.h"
#include "payload.h"
#include "adcs.h"
#include "transceiver.h"
#include "beacon.h"
#include <string.h>

/** @brief The ACK timeout of a pause or resume: 10 s (README: "the OBC waits the full 10 s", TM_PAUSE_ACK_TIMEOUT_MS). */
#define PAUSE_ACK_TIMEOUT_MS 10000u

/** @brief Names of the seven tasks, by table row (hostdoc:test_create_tasks_creates_all_seven_named_tasks). */
static const char *const k_names[TM_TASK_COUNT] = {
    [TM_IDX_PAYLOAD] = "PAYLOAD", [TM_IDX_EPS] = "EPS", [TM_IDX_COMMS] = "COMMS", [TM_IDX_ADCS] = "ADCS",
    [TM_IDX_OBDH] = "OBDH", [TM_IDX_TRANSCEIVER] = "TRANSCEIVER", [TM_IDX_BEACON] = "BEACON",
};

/**
 * @brief Creates the seven tasks, all running, and lets them start (needs the OBC role).
 * @param c Case state; a failure to create is recorded as a failed check.
 * @return true if tm_create_tasks() returned pdPASS.
 */
static bool create_all(tt_case_ctx_t *c)
{
    bool ok = tt_check_eq_i32(c, "create_all", pdPASS, tm_create_tasks(TM_TASK_ALL, 0));
    vTaskDelay(pdMS_TO_TICKS(30));   /* the stubs start (they have a lower priority than the OBC role) */
    return ok;
}

/** @brief Result slot used by the OBC-role jobs of the cases that start in the runner. */
static struct {
    BaseType_t created;       /**< tm_create_tasks() result. */
    uint32_t   faults;        /**< health_check() result. */
    UBaseType_t tasks_before; /**< Number of kernel tasks before the act. */
} s_job;

/**
 * @brief OBC-role job: creates all tasks.
 * @param arg Unused.
 */
static void job_create_all(void *arg)
{
    (void)arg;
    s_job.created = tm_create_tasks(TM_TASK_ALL, 0);
    vTaskDelay(pdMS_TO_TICKS(30));
}

/**
 * @brief OBC-role job: runs the health check and stores its result.
 * @param arg Unused.
 */
static void job_health_check(void *arg)
{
    (void)arg;
    s_job.faults = health_check();
}

/**
 * @brief OBC-role job: sets the health period to 100 ms and waits 250 ms (two periods) without checking.
 * @param arg Unused.
 */
static void job_health_period_then_wait(void *arg)
{
    (void)arg;
    health_config(pdMS_TO_TICKS(100));
    tt_wait_ms(250);
}

/**
 * @brief Case "get_task_handle_null_before_creation": before tm_create_tasks() every task handle is NULL.
 * @details
 * - Arrange: a fresh boot; nothing has created the subsystem tasks.
 * - Expected (hdr:task_management.h tm_get_task_handle: "NULL if the task is not found or not yet created"): NULL for all 7 bits.
 * - Injection: none. Context: runner.
 * - Host twin: `test_get_task_handle_null_before_creation`.
 * @param c Case state.
 */
static void case_get_task_handle_null_before_creation(tt_case_ctx_t *c)
{
    unsigned non_null = 0;
    for (uint32_t i = 0; i < TM_TASK_COUNT; i++) {
        if (tm_get_task_handle(1u << i) != NULL) { non_null++; }
    }
    tt_check_eq_u32(c, "non_null_handles", 0u, non_null);
}

/**
 * @brief Case "other_task_cannot_manage_tasks": a task other than the OBC task can create, pause, resume or reset no task.
 * @details
 * - Arrange: the OBC role creates all tasks. Then the runner (not the OBC task) calls the manager.
 * - Expected (hdr:task_management.h: "OBC task only: any other caller gets nothing done"): `tm_create_tasks` returns pdFAIL; `tm_pause_tasks(EPS)`
 *   and `tm_resume_tasks(EPS)` return TM_TASK_EPS and notify nothing (the EPS stub received no notification); `tm_reset_task(EPS)` and
 *   `tm_handle_health_faults(HEALTH_BIT_EPS)` keep EPS's handle and the number of kernel tasks.
 * - Injection: stub (task bodies), ctx (OBC role for setup).
 * - Host twin: `test_other_task_cannot_manage_tasks`.
 * @param c Case state.
 */
static void case_other_task_cannot_manage_tasks(tt_case_ctx_t *c)
{
    if (!tt_run_as_obc(job_create_all, NULL, 5000) || s_job.created != pdPASS) {
        tt_block(c, "obc_could_not_create_tasks");
        return;
    }
    TaskHandle_t eps = tm_get_task_handle(TM_TASK_EPS);
    UBaseType_t tasks = uxTaskGetNumberOfTasks();
    uint32_t notified = tt_stub_notify_count(TM_IDX_EPS);

    BaseType_t created = tm_create_tasks(TM_TASK_ALL, 0);
    uint32_t not_paused = tm_pause_tasks(TM_TASK_EPS);
    uint32_t not_resumed = tm_resume_tasks(TM_TASK_EPS);
    tm_reset_task(TM_TASK_EPS);
    tm_handle_health_faults(HEALTH_BIT_EPS);
    vTaskDelay(pdMS_TO_TICKS(20));

    tt_check_eq_i32(c, "create", pdFAIL, created);
    tt_check_eq_u32(c, "pause_not_acked", TM_TASK_EPS, not_paused);
    tt_check_eq_u32(c, "resume_not_acked", TM_TASK_EPS, not_resumed);
    tt_check_eq_u32(c, "eps_notifications", notified, tt_stub_notify_count(TM_IDX_EPS));
    tt_check(c, tm_get_task_handle(TM_TASK_EPS) == eps, "eps_handle_kept", "exp=same act=different");
    tt_check_eq_u32(c, "kernel_tasks", tasks, uxTaskGetNumberOfTasks());
    tt_check_eq_u32(c, "eps_instances", 1u, tt_stub_instances(TM_IDX_EPS));
}

/**
 * @brief Case "other_task_cannot_run_the_health_check": a task other than the OBC task cannot run the health check.
 * @details
 * - Arrange: the EPS stub is made unresponsive before the tasks are created, so EPS never reports to the health monitor.
 *   The OBC role creates all tasks, sets a 100 ms period and waits 250 ms: the period has elapsed and EPS is faulty.
 * - Expected (hdr:health.h / hostdoc:test_other_task_cannot_run_the_health_check: another task's check is not performed): the runner's
 *   `health_check()` returns 0; the OBC's check that follows still returns exactly `HEALTH_BIT_EPS`, which shows the runner's call did not
 *   consume the period. (The host test also counts watchdog refreshes; the IWDG handle is not readable on the board.)
 * - Injection: stub (unresponsive EPS), ctx.
 * - Host twin: `test_other_task_cannot_run_the_health_check` (weaker equivalent: no IWDG refresh count).
 * @param c Case state.
 */
static void case_other_task_cannot_run_the_health_check(tt_case_ctx_t *c)
{
    tt_stub_set_responsive(TM_IDX_EPS, false);
    if (!tt_run_as_obc(job_create_all, NULL, 5000) || s_job.created != pdPASS ||
        !tt_run_as_obc(job_health_period_then_wait, NULL, 5000)) {
        tt_block(c, "obc_setup_failed");
        return;
    }
    uint32_t from_runner = health_check();
    (void)tt_run_as_obc(job_health_check, NULL, 5000);
    tt_check_eq_u32(c, "runner_check", 0u, from_runner);
    tt_check_eq_u32(c, "obc_check_finds_eps", HEALTH_BIT_EPS, s_job.faults);
}

/**
 * @brief Case "create_tasks_creates_all_seven_named_tasks": tm_create_tasks(ALL) creates the 7 subsystem tasks, each under its own name.
 * @details
 * - Expected (hostdoc:test_create_tasks_creates_all_seven_named_tasks; hdr:task_management.h: returns pdPASS): pdPASS; the kernel gains exactly 7 tasks;
 *   each handle is non-NULL and its FreeRTOS name is the task's name.
 * - Injection: stub, ctx (OBC role).
 * - Host twin: `test_create_tasks_creates_all_seven_named_tasks`.
 * @param c Case state.
 */
static void case_create_tasks_creates_all_seven_named_tasks(tt_case_ctx_t *c)
{
    UBaseType_t before = uxTaskGetNumberOfTasks();
    create_all(c);
    tt_check_eq_u32(c, "tasks_gained", 7u, uxTaskGetNumberOfTasks() - before);
    for (uint32_t i = 0; i < TM_TASK_COUNT; i++) {
        TaskHandle_t h = tm_get_task_handle(1u << i);
        if (tt_check(c, h != NULL, k_names[i], "exp=handle act=NULL")) {
            tt_check(c, strcmp(pcTaskGetName(h), k_names[i]) == 0, k_names[i], "exp=%s act=%s", k_names[i], pcTaskGetName(h));
        }
    }
}

/**
 * @brief Case "task_number_equals_table_index": each task's FreeRTOS task number is its table row.
 * @details
 * - Expected (hdr:task_management.h: "When the task is created, that index becomes its FreeRTOS task number"): `uxTaskGetTaskNumber(handle) == i`.
 * - Injection: stub, ctx.
 * - Host twin: `test_task_number_equals_table_index`.
 * @param c Case state.
 */
static void case_task_number_equals_table_index(tt_case_ctx_t *c)
{
    create_all(c);
    for (uint32_t i = 0; i < TM_TASK_COUNT; i++) {
        TaskHandle_t h = tm_get_task_handle(1u << i);
        if (tt_check(c, h != NULL, k_names[i], "exp=handle act=NULL")) {
            tt_check_eq_u32(c, k_names[i], i, (uint32_t)uxTaskGetTaskNumber(h));
        }
    }
}

/**
 * @brief Case "health_expected_only_for_running_tasks": only tasks created running are expected to report health.
 * @details
 * - Arrange: EPS and COMMS created running, the other five paused.
 * - Expected (hostdoc:test_health_expected_only_for_running_tasks): `health_get_expected()` is exactly EPS | COMMS. A task created paused is
 *   paused: resuming PAYLOAD adds its health bit (the resume path only does that for a paused task).
 * - Injection: stub, ctx.
 * - Host twin: `test_health_expected_only_for_running_tasks`.
 * @param c Case state.
 */
static void case_health_expected_only_for_running_tasks(tt_case_ctx_t *c)
{
    tt_check_eq_i32(c, "create", pdPASS, tm_create_tasks(TM_TASK_EPS | TM_TASK_COMMS, TM_TASK_ALL & ~(TM_TASK_EPS | TM_TASK_COMMS)));
    vTaskDelay(pdMS_TO_TICKS(30));
    tt_check_eq_u32(c, "expected_running_only", HEALTH_BIT_EPS | HEALTH_BIT_COMMS, health_get_expected());
    tt_check_eq_u32(c, "resume_payload", 0u, tm_resume_tasks(TM_TASK_PAYLOAD));
    tt_check_eq_u32(c, "payload_expected_after_resume", HEALTH_BIT_EPS | HEALTH_BIT_COMMS | HEALTH_BIT_PAYLOAD, health_get_expected());
}

/**
 * @brief Case "create_failure_returns_pdFAIL": when a task cannot be created, tm_create_tasks() returns pdFAIL and stops.
 * @details
 * - Arrange (real heap exhaustion): a block is taken from the heap so that only the event group, PAYLOAD and EPS fit (the free heap is set to
 *   the cost of those two stacks and task control blocks plus 600 bytes, less than COMMS needs).
 * - Expected (hdr:task_management.h: "@return pdPASS on success, pdFAIL if any task creation failed"): the result is exactly pdFAIL; 2 tasks were
 *   created; the COMMS handle is NULL.
 * - Known issue: README:KI-9. The code forwards xTaskCreate()'s error code (errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY, -1), so this case FAILS by design.
 * - Injection: heap. Host twin: `test_create_failure_returns_pdFAIL` (weaker: it asserts != pdPASS).
 * @param c Case state.
 */
static void case_create_failure_returns_pdFAIL(tt_case_ctx_t *c)
{
    /* Cost of one task: its stack and its control block, each rounded up to 8 bytes with an 8-byte heap header. */
    const uint32_t one = ((512u * 4u + 8u + 7u) & ~7u) + ((sizeof(StaticTask_t) + 8u + 7u) & ~7u);
    const uint32_t keep = 2u * one + 600u;
    size_t free_now = xPortGetFreeHeapSize();
    if (free_now <= keep + 64u) { tt_block(c, "heap_too_small_to_arrange"); return; }
    void *hog = pvPortMalloc(free_now - keep);
    if (hog == NULL) { tt_block(c, "heap_hog_failed"); return; }

    UBaseType_t before = uxTaskGetNumberOfTasks();
    BaseType_t r = tm_create_tasks(TM_TASK_ALL, 0);
    UBaseType_t gained = uxTaskGetNumberOfTasks() - before;
    TaskHandle_t comms = tm_get_task_handle(TM_TASK_COMMS);
    vPortFree(hog);

    if (r == pdPASS) { tt_block(c, "all_tasks_fitted_heap_not_exhausted"); return; }
    tt_check_eq_i32(c, "result", pdFAIL, r);
    tt_check_eq_u32(c, "tasks_created_before_failure", 2u, gained);
    tt_check(c, comms == NULL, "comms_handle_null", "exp=NULL act=non-NULL");
    tt_note(c, "result=%d", (int)r);
}

/**
 * @brief Case "create_failure_when_event_group_fails_returns_pdFAIL": if the ACK event group cannot be created, no task is created and the result is pdFAIL.
 * @details
 * - Arrange (real heap exhaustion): the heap is filled until fewer than 32 bytes are free, less than an event group needs.
 * - Expected (hdr:task_management.h: pdFAIL if creation failed; hostdoc:test_create_failure_when_event_group_fails_returns_pdFAIL): pdFAIL and no task gained.
 *   The blocks are freed before the verdict is printed.
 * - Injection: heap. Host twin: `test_create_failure_when_event_group_fails_returns_pdFAIL`.
 * @param c Case state.
 */
static void case_create_failure_when_event_group_fails_returns_pdFAIL(tt_case_ctx_t *c)
{
    void *blocks[24];
    unsigned nb = 0;
    size_t sz = xPortGetFreeHeapSize();
    while (sz >= 8u && xPortGetFreeHeapSize() >= 32u && nb < 24u) {
        void *p = pvPortMalloc(sz);
        if (p != NULL) { blocks[nb++] = p; sz = xPortGetFreeHeapSize(); } else { sz -= 8u; }
    }
    size_t left = xPortGetFreeHeapSize();
    UBaseType_t before = uxTaskGetNumberOfTasks();
    BaseType_t r = tm_create_tasks(TM_TASK_ALL, 0);
    UBaseType_t gained = uxTaskGetNumberOfTasks() - before;
    for (unsigned i = 0; i < nb; i++) { vPortFree(blocks[i]); }

    if (left >= 32u) { tt_block(c, "heap_not_exhausted left=%u", (unsigned)left); return; }
    tt_check_eq_i32(c, "result", pdFAIL, r);
    tt_check_eq_u32(c, "tasks_gained", 0u, gained);
}

/**
 * @brief Case "pause_notifies_only_selected_tasks": a pause request reaches only the tasks in the mask.
 * @details
 * - Arrange: all tasks created; pause EPS and ADCS.
 * - Expected (hostdoc:test_pause_notifies_only_selected_tasks; hdr:task_management.h): the pause returns 0 (all acknowledged); the EPS and ADCS stubs
 *   received N_TASK_PAUSE; the other five received nothing.
 * - Injection: stub, ctx. Host twin: `test_pause_notifies_only_selected_tasks`.
 * @param c Case state.
 */
static void case_pause_notifies_only_selected_tasks(tt_case_ctx_t *c)
{
    create_all(c);
    tt_check_eq_u32(c, "pause_result", 0u, tm_pause_tasks(TM_TASK_EPS | TM_TASK_ADCS));
    for (uint32_t i = 0; i < TM_TASK_COUNT; i++) {
        uint32_t exp = (i == TM_IDX_EPS || i == TM_IDX_ADCS) ? N_TASK_PAUSE : 0u;
        tt_check_eq_u32(c, k_names[i], exp, tt_stub_last_notification(i));
    }
}

/**
 * @brief Case "pause_handshake_marks_paused_and_drops_health_bit": a completed pause removes the task from health monitoring.
 * @details
 * - Arrange: all tasks created; EPS and COMMS are expected to report health.
 * - Expected (hostdoc:test_pause_handshake_marks_paused_and_drops_health_bit; hdr:task_management.h tm_check_pause: a pause is acknowledged): the pause returns 0;
 *   the EPS bit leaves `health_get_expected()`, the COMMS bit stays. (The static `paused` flag and the ACK event group are not readable on the board.)
 * - Injection: stub, ctx. Host twin: `test_pause_handshake_marks_paused_and_drops_health_bit`.
 * @param c Case state.
 */
static void case_pause_handshake_marks_paused_and_drops_health_bit(tt_case_ctx_t *c)
{
    create_all(c);
    tt_check_eq_u32(c, "eps_expected_before", HEALTH_BIT_EPS, health_get_expected() & HEALTH_BIT_EPS);
    tt_check_eq_u32(c, "pause_result", 0u, tm_pause_tasks(TM_TASK_EPS));
    tt_check_eq_u32(c, "eps_dropped", 0u, health_get_expected() & HEALTH_BIT_EPS);
    tt_check_eq_u32(c, "comms_kept", HEALTH_BIT_COMMS, health_get_expected() & HEALTH_BIT_COMMS);
}

/**
 * @brief Case "resume_handshake_restores_health_bit": resuming a paused task restores its health monitoring.
 * @details
 * - Arrange: all tasks created; pause EPS, then resume it.
 * - Expected (hostdoc:test_resume_handshake_restores_health_bit): both handshakes return 0; the EPS health bit is expected again.
 * - Injection: stub, ctx. Host twin: `test_resume_handshake_restores_health_bit`.
 * @param c Case state.
 */
static void case_resume_handshake_restores_health_bit(tt_case_ctx_t *c)
{
    create_all(c);
    tt_check_eq_u32(c, "pause_result", 0u, tm_pause_tasks(TM_TASK_EPS));
    tt_check_eq_u32(c, "resume_result", 0u, tm_resume_tasks(TM_TASK_EPS));
    tt_check_eq_u32(c, "eps_expected_again", HEALTH_BIT_EPS, health_get_expected() & HEALTH_BIT_EPS);
}

/**
 * @brief Case "paused_task_defers_other_notifications": a paused task keeps (defers) the commands it receives instead of losing them.
 * @details
 * - Arrange: EPS is notified `N_EPS_NEW_THRESHOLDS`, then paused (both reach it in one value, because the OBC role does not block in between);
 *   then it is notified `N_EPS_ENABLE_AUTO_HEAT` while paused; then resumed.
 * - Expected (hdr:task_management.h tm_check_pause: "defers unrelated notifications"): after the pause the deferred bits are `N_EPS_NEW_THRESHOLDS`;
 *   while paused the other bit is deferred too; after the resume both are still there.
 * - Injection: stub, ctx. Host twin: `test_paused_task_defers_other_notifications`.
 * @param c Case state.
 */
static void case_paused_task_defers_other_notifications(tt_case_ctx_t *c)
{
    create_all(c);
    TaskHandle_t eps = tm_get_task_handle(TM_TASK_EPS);
    (void)xTaskNotify(eps, N_EPS_NEW_THRESHOLDS, eSetBits);
    tt_check_eq_u32(c, "pause_result", 0u, tm_pause_tasks(TM_TASK_EPS));
    tt_check_eq_u32(c, "deferred_with_pause", N_EPS_NEW_THRESHOLDS, tt_stub_deferred(TM_IDX_EPS));
    (void)xTaskNotify(eps, N_EPS_ENABLE_AUTO_HEAT, eSetBits);
    vTaskDelay(pdMS_TO_TICKS(30));
    tt_check_eq_u32(c, "deferred_while_paused", N_EPS_NEW_THRESHOLDS | N_EPS_ENABLE_AUTO_HEAT, tt_stub_deferred(TM_IDX_EPS));
    tt_check_eq_u32(c, "resume_result", 0u, tm_resume_tasks(TM_TASK_EPS));
    tt_check_eq_u32(c, "deferred_after_resume", N_EPS_NEW_THRESHOLDS | N_EPS_ENABLE_AUTO_HEAT, tt_stub_deferred(TM_IDX_EPS));
}

/**
 * @brief Case "unresponsive_task_times_out_and_pause_returns": a task that never answers makes the pause wait the full 10 s, then the OBC carries on.
 * @details
 * - Arrange: the EPS stub ignores every notification; pause EPS and COMMS.
 * - Expected (README: "the OBC waits the full 10 s" = TM_PAUSE_ACK_TIMEOUT_MS; hdr:task_management.h: returns the tasks that did not acknowledge): the
 *   result is exactly `TM_TASK_EPS`; the call lasts 10,000,000 us with a tolerance of 1,002 us (one 1 ms kernel tick, TS-4, plus 2 us of TIM5);
 *   COMMS, which answered, leaves the health bits; EPS stays expected so the health monitor can reset it.
 * - Injection: stub (unresponsive EPS), ctx. Host twin: `test_unresponsive_task_times_out_and_pause_returns`. Timeout 25 s (2 x 10 s + 5 s).
 * @param c Case state.
 */
static void case_unresponsive_task_times_out_and_pause_returns(tt_case_ctx_t *c)
{
    tt_stub_set_responsive(TM_IDX_EPS, false);   /* before it starts: a stub that is already waiting answers once more */
    create_all(c);
    uint32_t t0 = tt_now_us();
    uint32_t missing = tm_pause_tasks(TM_TASK_EPS | TM_TASK_COMMS);
    uint32_t dt = tt_now_us() - t0;
    tt_check_eq_u32(c, "missing", TM_TASK_EPS, missing);
    tt_check_near_u32(c, "wait_us", PAUSE_ACK_TIMEOUT_MS * 1000u, 1002u, dt);
    tt_check_eq_u32(c, "comms_dropped", 0u, health_get_expected() & HEALTH_BIT_COMMS);
    tt_check_eq_u32(c, "eps_still_expected", HEALTH_BIT_EPS, health_get_expected() & HEALTH_BIT_EPS);
    tt_note(c, "wait_us=%lu", (unsigned long)dt);
}

/**
 * @brief Case "pause_and_resume_pending_together_leaves_task_running": if PAUSE and RESUME are pending together, the resume wins (was KI-4).
 * @details
 * - Arrange: EPS is sent N_TASK_PAUSE and N_TASK_RESUME before it runs.
 * - Expected (hdr:task_management.h tm_check_pause: "A resume wins over a pause that arrives with it"; README:KI-4): EPS keeps its health bit
 *   (it is not paused, which would remove the bit).
 * - Injection: stub, ctx. Host twin: `test_pause_and_resume_pending_together_leaves_task_running`.
 * @param c Case state.
 */
static void case_pause_and_resume_pending_together_leaves_task_running(tt_case_ctx_t *c)
{
    create_all(c);
    TaskHandle_t eps = tm_get_task_handle(TM_TASK_EPS);
    (void)xTaskNotify(eps, N_TASK_PAUSE, eSetBits);
    (void)xTaskNotify(eps, N_TASK_RESUME, eSetBits);
    vTaskDelay(pdMS_TO_TICKS(30));
    tt_check_eq_u32(c, "eps_expected", HEALTH_BIT_EPS, health_get_expected() & HEALTH_BIT_EPS);
}

/**
 * @brief Case "resume_ack_does_not_count_as_pause_ack": the acknowledgement of a resume is never taken for that of a pause (spec §5.2.1 rule 7).
 * @details
 * - Arrange: a resume from an abandoned state change is still pending in EPS when the OBC pauses EPS and COMMS.
 * - Expected (hdr:task_management.h: resume wins, "with its own ACK bit"; hostdoc spec §5.2.1 rule 7): the result is exactly `TM_TASK_EPS`
 *   (EPS did not pause, so it did not acknowledge the pause; the call takes the full 10 s); EPS stays expected, COMMS leaves the health bits.
 * - Injection: stub, ctx. Host twin: `test_resume_ack_does_not_count_as_pause_ack`. Timeout 25 s.
 * @param c Case state.
 */
static void case_resume_ack_does_not_count_as_pause_ack(tt_case_ctx_t *c)
{
    create_all(c);
    (void)xTaskNotify(tm_get_task_handle(TM_TASK_EPS), N_TASK_RESUME, eSetBits);
    uint32_t missing = tm_pause_tasks(TM_TASK_EPS | TM_TASK_COMMS);
    tt_check_eq_u32(c, "missing", TM_TASK_EPS, missing);
    tt_check_eq_u32(c, "eps_still_expected", HEALTH_BIT_EPS, health_get_expected() & HEALTH_BIT_EPS);
    tt_check_eq_u32(c, "comms_dropped", 0u, health_get_expected() & HEALTH_BIT_COMMS);
}

/**
 * @brief Case "running_task_acknowledges_resume": a running task acknowledges a resume, so pause and resume complete without the ACK timeout.
 * @details
 * - Arrange: resume all (none was paused), pause EPS, resume EPS.
 * - Expected (hdr:task_management.h: "a task that is already running acknowledges a resume too"): all three return 0, and the three handshakes together take
 *   less than the 10 s ACK timeout (a missing acknowledgement would cost the whole timeout).
 * - Injection: stub, ctx. Host twin: `test_running_task_acknowledges_resume`.
 * @param c Case state.
 */
static void case_running_task_acknowledges_resume(tt_case_ctx_t *c)
{
    create_all(c);
    uint32_t t0 = tt_now_us();
    tt_check_eq_u32(c, "resume_all", 0u, tm_resume_tasks(TM_TASK_ALL));
    tt_check_eq_u32(c, "pause_eps", 0u, tm_pause_tasks(TM_TASK_EPS));
    tt_check_eq_u32(c, "resume_eps", 0u, tm_resume_tasks(TM_TASK_EPS));
    uint32_t dt = tt_now_us() - t0;
    tt_check(c, dt < PAUSE_ACK_TIMEOUT_MS * 1000u, "below_ack_timeout", "exp<%lu act=%lu", (unsigned long)(PAUSE_ACK_TIMEOUT_MS * 1000u), (unsigned long)dt);
    tt_note(c, "total_us=%lu", (unsigned long)dt);
}

/**
 * @brief Case "health_fault_on_obdh_resets_obdh_not_eps": a health fault on OBDH restarts only OBDH.
 * @details
 * - Arrange: all tasks created; `tm_handle_health_faults(HEALTH_BIT_OBDH)`.
 * - Expected (hostdoc:test_health_fault_on_obdh_resets_obdh_not_eps): the OBDH stub started a second time (a restarted task), EPS did not; the number of kernel
 *   tasks is unchanged (one deleted, one created); the new OBDH handle is not NULL and has task number `TM_IDX_OBDH`; OBDH is expected to report health again.
 *   (The host test also checks the handle differs; the heap may return the same address, so the board uses the start counter.)
 * - Injection: stub, ctx. Host twin: `test_health_fault_on_obdh_resets_obdh_not_eps`.
 * @param c Case state.
 */
static void case_health_fault_on_obdh_resets_obdh_not_eps(tt_case_ctx_t *c)
{
    create_all(c);
    TaskHandle_t old_eps = tm_get_task_handle(TM_TASK_EPS);
    UBaseType_t tasks = uxTaskGetNumberOfTasks();
    tm_handle_health_faults(HEALTH_BIT_OBDH);
    vTaskDelay(pdMS_TO_TICKS(30));
    TaskHandle_t new_obdh = tm_get_task_handle(TM_TASK_OBDH);
    tt_check_eq_u32(c, "obdh_instances", 2u, tt_stub_instances(TM_IDX_OBDH));
    tt_check_eq_u32(c, "eps_instances", 1u, tt_stub_instances(TM_IDX_EPS));
    tt_check(c, tm_get_task_handle(TM_TASK_EPS) == old_eps, "eps_handle_kept", "exp=same act=different");
    tt_check_eq_u32(c, "kernel_tasks", tasks, uxTaskGetNumberOfTasks());
    if (tt_check(c, new_obdh != NULL, "obdh_handle", "exp=handle act=NULL")) {
        tt_check_eq_u32(c, "obdh_task_number", TM_IDX_OBDH, (uint32_t)uxTaskGetTaskNumber(new_obdh));
    }
    tt_check_eq_u32(c, "obdh_expected", HEALTH_BIT_OBDH, health_get_expected() & HEALTH_BIT_OBDH);
}

/**
 * @brief Case "reset_task_restarts_only_that_task": tm_reset_task() restarts only the task it names.
 * @details
 * - Arrange: all tasks created; `tm_reset_task(TM_TASK_EPS)`.
 * - Expected (hostdoc:test_reset_task_restarts_only_that_task; hdr:task_management.h): the EPS stub started twice, COMMS once; the kernel task count is
 *   unchanged; the new EPS task has task number `TM_IDX_EPS`.
 * - Injection: stub, ctx. Host twin: `test_reset_task_restarts_only_that_task`.
 * @param c Case state.
 */
static void case_reset_task_restarts_only_that_task(tt_case_ctx_t *c)
{
    create_all(c);
    UBaseType_t tasks = uxTaskGetNumberOfTasks();
    TaskHandle_t comms = tm_get_task_handle(TM_TASK_COMMS);
    tm_reset_task(TM_TASK_EPS);
    vTaskDelay(pdMS_TO_TICKS(30));
    TaskHandle_t eps = tm_get_task_handle(TM_TASK_EPS);
    tt_check_eq_u32(c, "eps_instances", 2u, tt_stub_instances(TM_IDX_EPS));
    tt_check_eq_u32(c, "comms_instances", 1u, tt_stub_instances(TM_IDX_COMMS));
    tt_check(c, tm_get_task_handle(TM_TASK_COMMS) == comms, "comms_handle_kept", "exp=same act=different");
    tt_check_eq_u32(c, "kernel_tasks", tasks, uxTaskGetNumberOfTasks());
    if (tt_check(c, eps != NULL, "eps_handle", "exp=handle act=NULL")) {
        tt_check_eq_u32(c, "eps_task_number", TM_IDX_EPS, (uint32_t)uxTaskGetTaskNumber(eps));
    }
}

/**
 * @brief Case "reset_of_a_task_that_failed_to_restart_changes_nothing": a reset of a task whose re-creation failed changes nothing.
 * @details
 * - Arrange (simulated fault, inj=sim): the next xTaskCreate() call fails, so `tm_reset_task(COMMS)` deletes COMMS and cannot recreate it (its handle stays NULL).
 *   A second reset of COMMS follows.
 * - Expected (hostdoc:test_reset_of_a_task_that_failed_to_restart_changes_nothing; hdr:task_management.h): after the first reset the COMMS handle is NULL; the second reset
 *   suspends, deletes and creates nothing: the handle stays NULL, the kernel task count does not change, and the caller (the OBC role) keeps running.
 *   Reported as "behaviour under a simulated fault".
 * - Injection: sim. Host twin: `test_reset_of_a_task_that_failed_to_restart_changes_nothing`.
 * @param c Case state.
 */
static void case_reset_of_a_task_that_failed_to_restart_changes_nothing(tt_case_ctx_t *c)
{
    create_all(c);
    tt_sim_fail_task_create_in(1);
    tm_reset_task(TM_TASK_COMMS);
    tt_sim_fail_task_create_in(0);
    tt_check(c, tm_get_task_handle(TM_TASK_COMMS) == NULL, "handle_null_after_failed_restart", "exp=NULL act=non-NULL");
    UBaseType_t tasks = uxTaskGetNumberOfTasks();
    tm_reset_task(TM_TASK_COMMS);
    tt_check(c, tm_get_task_handle(TM_TASK_COMMS) == NULL, "handle_null_after_second_reset", "exp=NULL act=non-NULL");
    tt_check_eq_u32(c, "kernel_tasks", tasks, uxTaskGetNumberOfTasks());
    tt_check_eq_u32(c, "comms_instances", 1u, tt_stub_instances(TM_IDX_COMMS));
}

/**
 * @brief Job for the "current_index" case: runs in the OBC role, checks the rows seen by the stubs and the OBC index.
 * @param arg Case state (tt_case_ctx_t *).
 */
static void job_current_index(void *arg)
{
    tt_case_ctx_t *c = (tt_case_ctx_t *)arg;
    create_all(c);
    tt_check_eq_i32(c, "obc_index", (int)TM_OBC_INDEX, tm_current_index());
    for (uint32_t i = 0; i < TM_TASK_COUNT; i++) {
        tt_check_eq_i32(c, k_names[i], (int)i, tt_stub_index_seen(i));
    }
    tm_handle_health_faults(HEALTH_BIT_EPS);
    vTaskDelay(pdMS_TO_TICKS(30));
    tt_check_eq_u32(c, "eps_restarted", 2u, tt_stub_instances(TM_IDX_EPS));
    tt_check_eq_i32(c, "eps_index_after_restart", (int)TM_IDX_EPS, tt_stub_index_seen(TM_IDX_EPS));
}

/**
 * @brief Case "current_index_identifies_clients": tm_current_index() gives each task its row, the OBC task TM_OBC_INDEX, any other task -1; a restarted task keeps its row.
 * @details
 * - Arrange: the OBC role creates all tasks; each stub calls `tm_current_index()` in its own context when it starts; the OBC role calls it too; the runner
 *   (a task outside the table, whose task number is the default 0 like PAYLOAD's) calls it; EPS is restarted by a health fault and calls it again.
 * - Expected (hdr:task_management.h: "0 to TM_TASK_COUNT - 1 for a task of the table, TM_OBC_INDEX for the OBC task, -1 for any other task"; a restarted task keeps its row):
 *   row i for stub i; `TM_OBC_INDEX` in the OBC role; -1 in the runner; EPS still row 1 after its restart.
 * - Injection: stub, ctx. Host twin: `test_current_index_identifies_clients`.
 * @param c Case state.
 */
static void case_current_index_identifies_clients(tt_case_ctx_t *c)
{
    if (!tt_run_as_obc(job_current_index, c, 5000)) {
        tt_check(c, false, "obc_job_finished", "exp=true act=false");
        return;
    }
    tt_check_eq_i32(c, "runner_index", -1, tm_current_index());
}

/**
 * @brief Case "table_ack_bits_match_tm_bits": each of the 7 task rows can be paused and resumed alone, which holds only if its ACK bits are right.
 * @details
 * - Arrange: all tasks created; for each row i: pause it alone, resume it alone.
 * - Expected (hdr:events.h: the ACK bit of row i is `1 << i`, the resume ACK bit is that shifted by EV_RESUME_ACK_SHIFT; hdr:task_management.h): each of the 14
 *   handshakes returns 0, and all of them together take less than the 10 s ACK timeout (a wrong ACK bit would time out).
 *   Replaces the host test, which reads the static table (`task_table[i].ack_bit`, `.name`); the names are checked in `create_tasks_creates_all_seven_named_tasks`.
 * - Injection: stub, ctx. Host twin: `test_table_ack_bits_match_tm_bits` (weaker: behavioural).
 * @param c Case state.
 */
static void case_table_ack_bits_match_tm_bits(tt_case_ctx_t *c)
{
    create_all(c);
    uint32_t t0 = tt_now_us();
    for (uint32_t i = 0; i < TM_TASK_COUNT; i++) {
        tt_check_eq_u32(c, k_names[i], 0u, tm_pause_tasks(1u << i) | tm_resume_tasks(1u << i));
    }
    uint32_t dt = tt_now_us() - t0;
    tt_check(c, dt < PAUSE_ACK_TIMEOUT_MS * 1000u, "below_ack_timeout", "exp<%lu act=%lu", (unsigned long)(PAUSE_ACK_TIMEOUT_MS * 1000u), (unsigned long)dt);
}

/** @brief Case table of the suite. */
static const tt_case_t s_cases[] = {
    TT_CASE("get_task_handle_null_before_creation",     case_get_task_handle_null_before_creation,     TT_CTX_RUNNER, 0,     "hdr:task_management.h", "test_get_task_handle_null_before_creation", "none", NULL),
    TT_CASE("other_task_cannot_manage_tasks",           case_other_task_cannot_manage_tasks,           TT_CTX_RUNNER, 0,     "hdr:task_management.h", "test_other_task_cannot_manage_tasks",       "stub", NULL),
    TT_CASE("other_task_cannot_run_the_health_check",   case_other_task_cannot_run_the_health_check,   TT_CTX_RUNNER, 0,     "hdr:health.h",          "test_other_task_cannot_run_the_health_check",   "stub", NULL),
    TT_CASE("create_tasks_creates_all_seven_named_tasks", case_create_tasks_creates_all_seven_named_tasks, TT_CTX_OBC, 0,   "hostdoc:test_create_tasks_creates_all_seven_named_tasks", "test_create_tasks_creates_all_seven_named_tasks", "stub", NULL),
    TT_CASE("task_number_equals_table_index",           case_task_number_equals_table_index,           TT_CTX_OBC,    0,     "hdr:task_management.h", "test_task_number_equals_table_index",       "stub", NULL),
    TT_CASE("health_expected_only_for_running_tasks",   case_health_expected_only_for_running_tasks,   TT_CTX_OBC,    0,     "hostdoc:test_health_expected_only_for_running_tasks", "test_health_expected_only_for_running_tasks", "stub", NULL),
    TT_CASE("create_failure_returns_pdFAIL",            case_create_failure_returns_pdFAIL,            TT_CTX_OBC,    0,     "hdr:task_management.h", "test_create_failure_returns_pdFAIL",         "heap", "KI-9"),
    TT_CASE("create_failure_when_event_group_fails_returns_pdFAIL", case_create_failure_when_event_group_fails_returns_pdFAIL, TT_CTX_OBC, 0, "hdr:task_management.h", "test_create_failure_when_event_group_fails_returns_pdFAIL", "heap", NULL),
    TT_CASE("pause_notifies_only_selected_tasks",       case_pause_notifies_only_selected_tasks,       TT_CTX_OBC,    0,     "hdr:task_management.h", "test_pause_notifies_only_selected_tasks",   "stub", NULL),
    TT_CASE("pause_handshake_marks_paused_and_drops_health_bit", case_pause_handshake_marks_paused_and_drops_health_bit, TT_CTX_OBC, 0, "hostdoc:test_pause_handshake_marks_paused_and_drops_health_bit", "test_pause_handshake_marks_paused_and_drops_health_bit", "stub", NULL),
    TT_CASE("resume_handshake_restores_health_bit",     case_resume_handshake_restores_health_bit,     TT_CTX_OBC,    0,     "hostdoc:test_resume_handshake_restores_health_bit", "test_resume_handshake_restores_health_bit", "stub", NULL),
    TT_CASE("paused_task_defers_other_notifications",   case_paused_task_defers_other_notifications,   TT_CTX_OBC,    0,     "hdr:task_management.h", "test_paused_task_defers_other_notifications", "stub", NULL),
    TT_CASE("unresponsive_task_times_out_and_pause_returns", case_unresponsive_task_times_out_and_pause_returns, TT_CTX_OBC, 25000, "README:KI-5", "test_unresponsive_task_times_out_and_pause_returns", "stub", NULL),
    TT_CASE("pause_and_resume_pending_together_leaves_task_running", case_pause_and_resume_pending_together_leaves_task_running, TT_CTX_OBC, 0, "README:KI-4", "test_pause_and_resume_pending_together_leaves_task_running", "stub", "KI-4"),
    TT_CASE("resume_ack_does_not_count_as_pause_ack",   case_resume_ack_does_not_count_as_pause_ack,   TT_CTX_OBC,    25000, "hdr:task_management.h", "test_resume_ack_does_not_count_as_pause_ack", "stub", NULL),
    TT_CASE("running_task_acknowledges_resume",         case_running_task_acknowledges_resume,         TT_CTX_OBC,    15000, "hdr:task_management.h", "test_running_task_acknowledges_resume", "stub", NULL),
    TT_CASE("health_fault_on_obdh_resets_obdh_not_eps", case_health_fault_on_obdh_resets_obdh_not_eps, TT_CTX_OBC,    0,     "hostdoc:test_health_fault_on_obdh_resets_obdh_not_eps", "test_health_fault_on_obdh_resets_obdh_not_eps", "stub", NULL),
    TT_CASE("reset_task_restarts_only_that_task",       case_reset_task_restarts_only_that_task,       TT_CTX_OBC,    0,     "hdr:task_management.h", "test_reset_task_restarts_only_that_task",   "stub", NULL),
    TT_CASE("reset_of_a_task_that_failed_to_restart_changes_nothing", case_reset_of_a_task_that_failed_to_restart_changes_nothing, TT_CTX_OBC, 0, "hostdoc:test_reset_of_a_task_that_failed_to_restart_changes_nothing", "test_reset_of_a_task_that_failed_to_restart_changes_nothing", "sim", NULL),
    TT_CASE("current_index_identifies_clients",         case_current_index_identifies_clients,         TT_CTX_RUNNER, 0,     "hdr:task_management.h", "test_current_index_identifies_clients",     "stub", NULL),
    TT_CASE("table_ack_bits_match_tm_bits",             case_table_ack_bits_match_tm_bits,             TT_CTX_OBC,    15000, "hdr:events.h",          "test_table_ack_bits_match_tm_bits",           "stub", NULL),
};

/** @brief The suite: no regions, one boot per case (static module state). */
const tt_suite_t tt_suite_task_management = { "task_management", 0u, true, s_cases, sizeof(s_cases) / sizeof(s_cases[0]), 0u };

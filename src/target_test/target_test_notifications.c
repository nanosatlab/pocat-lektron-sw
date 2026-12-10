/**
 * @file target_test_notifications.c
 * @brief On-target suite "notifications": task notifications on the real FreeRTOS kernel and the bit map (NOT flight software).
 *
 * @details
 * **Context.** Host twin: test/suites/test_notifications.c (9 tests). Here the same behaviour is
 * checked with the real kernel, the real `wait_for_notification()` (src/utils/notifications.c) and the
 * real constants of notifications.h, events.h and task_management.h.
 *
 * **Classes.**
 * - A (6 cases): the three `wait_for_notification()` tests and the three bit-map tests.
 * - C (3 host tests): the three self-tests of the fake FreeRTOS (`fake_queue_is_fifo_and_reports_full`,
 *   `fake_event_wait_returns_bits_and_clears`, `fake_detects_forever_block`) test the host fake, which
 *   does not exist on the board. Two target-only cases (`tgt_kernel_queue_fifo_full`,
 *   `tgt_kernel_event_wait_clears`) check the same rules on the real kernel; the forever-block
 *   detection has no equivalent (the real kernel simply blocks).
 *
 * **Regions.** None. **Isolation.** One shared boot (TS-5): no case keeps state past its end.
 * **Injections.** None; the helper task of `set_bits_notifications_accumulate` is a plain task.
 */

#include "tt_harness.h"
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"
#include "event_groups.h"
#include "notifications.h"
#include "task_management.h"
#include "events.h"

/** @brief Value the helper task read with wait_for_notification(0). */
static volatile uint32_t s_helper_value;
/** @brief Given by the helper task when it has read its notification. */
static SemaphoreHandle_t s_helper_done;

/**
 * @brief Helper task: reads its notification once with the real wrapper, reports it and ends.
 * @param arg Unused.
 */
static void helper_wait_once(void *arg)
{
    (void)arg;
    s_helper_value = wait_for_notification(0);
    (void)xSemaphoreGive(s_helper_done);
    vTaskDelete(NULL);
}

/**
 * @brief Case "wait_returns_zero_when_nothing_pending": a non-blocking poll with nothing pending returns 0.
 * @details
 * - Arrange: the worker task has never been notified (fresh boot).
 * - Expected (hdr:notifications.h: "a return value of 0 means no notification arrived"): `wait_for_notification(0)` returns 0.
 * - Host twin: `test_wait_returns_zero_when_nothing_pending`.
 * @param c Case state.
 */
static void case_wait_returns_zero_when_nothing_pending(tt_case_ctx_t *c)
{
    tt_check_eq_u32(c, "value", 0u, wait_for_notification(0));
}

/**
 * @brief Case "wait_returns_pending_bits_and_drains_them": the function returns every pending bit and clears them.
 * @details
 * - Arrange: the task notifies itself with `N_OBC_UPDATE_TIME | N_OBC_HARD_REBOOT` (eSetBits).
 * - Expected (hdr:notifications.h: "The notification value is always fully drained"): the first call returns both bits; the second returns 0.
 * - Host twin: `test_wait_returns_pending_bits_and_drains_them`.
 * @param c Case state.
 */
static void case_wait_returns_pending_bits_and_drains_them(tt_case_ctx_t *c)
{
    const uint32_t bits = N_OBC_UPDATE_TIME | N_OBC_HARD_REBOOT;
    (void)xTaskNotify(xTaskGetCurrentTaskHandle(), bits, eSetBits);
    tt_check_eq_u32(c, "first_call", bits, wait_for_notification(0));
    tt_check_eq_u32(c, "second_call", 0u, wait_for_notification(0));
}

/**
 * @brief Case "set_bits_notifications_accumulate": two eSetBits notifications sent before the task reads are merged.
 * @details
 * - Arrange: a helper task of lower priority than the worker is created; it cannot run until the
 *   worker blocks. The worker notifies it with `N_COMMS_NEW_CONFIG`, then with `N_COMMS_STOP_RF`,
 *   then sleeps 50 ms so the helper runs and reads once.
 * - Expected (FreeRTOS V11.2.0 xTaskNotify, eSetBits: "the notification value is bitwise ORed"): the helper reads both bits in one value.
 * - Host twin: `test_set_bits_notifications_accumulate`.
 * @param c Case state.
 */
static void case_set_bits_notifications_accumulate(tt_case_ctx_t *c)
{
    TaskHandle_t h = NULL;
    s_helper_value = 0u;
    s_helper_done = xSemaphoreCreateBinary();
    if (s_helper_done == NULL ||
        xTaskCreate(helper_wait_once, "NOTH", 256, NULL, TRANSCEIVER_PRIORITY - 1, &h) != pdPASS) {
        tt_block(c, "helper_task_not_created");
        return;
    }
    (void)xTaskNotify(h, N_COMMS_NEW_CONFIG, eSetBits);
    (void)xTaskNotify(h, N_COMMS_STOP_RF, eSetBits);
    bool done = (xSemaphoreTake(s_helper_done, pdMS_TO_TICKS(1000)) == pdTRUE);
    tt_check(c, done, "helper_finished", "exp=true act=false");
    tt_check_eq_u32(c, "value", N_COMMS_NEW_CONFIG | N_COMMS_STOP_RF, s_helper_value);
    vSemaphoreDelete(s_helper_done);
}

/**
 * @brief Case "global_pause_resume_bits_do_not_collide_with_task_bits": bits 30 and 29 are global and no per-task bit uses them.
 * @details
 * - Arrange: the OR of every `N_<TASK>_*` bit defined in notifications.h.
 * - Expected (hdr:notifications.h: `N_TASK_PAUSE (1u << 30)`, `N_TASK_RESUME (1u << 29)`): none of them overlaps
 *   PAUSE or RESUME; PAUSE == 0x40000000 and RESUME == 0x20000000; they differ.
 * - Host twin: `test_global_pause_resume_bits_do_not_collide_with_task_bits`.
 * @note When a new `N_*` bit is added to notifications.h, add it to the list here too.
 * @param c Case state.
 */
static void case_global_pause_resume_bits_do_not_collide_with_task_bits(tt_case_ctx_t *c)
{
    const uint32_t task_bits =
        N_ADCS_DESIRED_STATE_IDLE | N_ADCS_DESIRED_STATE_DETUMBLING | N_ADCS_DESIRED_STATE_NADIR |
        N_ADCS_NEW_CALIBRATION | N_ADCS_NEW_TLE |
        N_OBC_EXIT_STATE_TO_OBC_STATE_NOMINAL | N_OBC_EXIT_STATE_TO_OBC_STATE_CONTINGENCY |
        N_OBC_EXIT_STATE_TO_OBC_STATE_SURVIVAL |
        N_OBC_UPDATE_TIME | N_OBC_HARD_REBOOT | N_OBC_SOFT_REBOOT | N_OBC_PERIPHERALS_REBOOT | N_OBC_PING_RECEIVED |
        N_COMMS_NEW_CONFIG | N_COMMS_NEW_PARAMS | N_COMMS_STOP_RF | N_COMMS_RESUME_RF | N_COMMS_TRANSMIT_BEACON |
        N_COMMS_NEW_BEACON_PERIOD |
        N_TRANSCEIVER_RADIO_IRQ_BIT | N_TRANSCEIVER_TX_READY_BIT | N_TRANSCEIVER_ARQ_DL_BIT |
        N_EPS_NEW_THRESHOLDS | N_EPS_ENABLE_AUTO_HEAT | N_EPS_DISABLE_AUTO_HEAT |
        N_OBDH_CLEAR_PAYLOAD | N_OBDH_CLEAR_FLASH | N_OBDH_CLEAR_HT |
        N_PAYLOAD_ACTIVATE | N_PAYLOAD_DEACTIVATE;

    tt_check_eq_u32(c, "task_bits_overlap", 0u, task_bits & (N_TASK_PAUSE | N_TASK_RESUME));
    tt_check(c, N_TASK_PAUSE != N_TASK_RESUME, "pause_differs_from_resume", "exp=different act=equal");
    tt_check_eq_u32(c, "pause_value", 1u << 30, N_TASK_PAUSE);
    tt_check_eq_u32(c, "resume_value", 1u << 29, N_TASK_RESUME);
}

/**
 * @brief Case "exit_state_group_mask_is_three_bits": the exit-state mask has exactly the NOMINAL, CONTINGENCY and SURVIVAL bits.
 * @details
 * - Expected (hdr:notifications.h: bits 0, 1 and 3; bit 2 "is not used"): `N_OBC_EXIT_STATE_GROUP_MASK == (1<<0)|(1<<1)|(1<<3)`.
 * - Host twin: `test_exit_state_group_mask_is_three_bits`.
 * @param c Case state.
 */
static void case_exit_state_group_mask_is_three_bits(tt_case_ctx_t *c)
{
    tt_check_eq_u32(c, "mask", (1u << 0) | (1u << 1) | (1u << 3), N_OBC_EXIT_STATE_GROUP_MASK);
}

/**
 * @brief Case "tm_task_bits_equal_ack_event_bits": every TM_TASK_* bit equals that task's EV_*_ACK bit.
 * @details
 * - Expected (hdr:task_management.h: "Bit TM_IDX_X selects the row TM_IDX_X"; hdr:events.h: ACK bit of row i is 1 << i):
 *   TM_TASK_x == EV_x_ACK for the seven tasks.
 * - Host twin: `test_tm_task_bits_equal_ack_event_bits`.
 * @param c Case state.
 */
static void case_tm_task_bits_equal_ack_event_bits(tt_case_ctx_t *c)
{
    tt_check_eq_u32(c, "payload", TM_TASK_PAYLOAD, EV_PAYLOAD_ACK);
    tt_check_eq_u32(c, "eps", TM_TASK_EPS, EV_EPS_ACK);
    tt_check_eq_u32(c, "comms", TM_TASK_COMMS, EV_COMMS_ACK);
    tt_check_eq_u32(c, "adcs", TM_TASK_ADCS, EV_ADCS_ACK);
    tt_check_eq_u32(c, "obdh", TM_TASK_OBDH, EV_OBDH_ACK);
    tt_check_eq_u32(c, "transceiver", TM_TASK_TRANSCEIVER, EV_TRANSCEIVER_ACK);
    tt_check_eq_u32(c, "beacon", TM_TASK_BEACON, EV_BEACON_ACK);
}

/**
 * @brief Case "tgt_kernel_queue_fifo_full": the real kernel queue is FIFO, copies by value and refuses a send when full.
 * @details
 * - Arrange: a queue of 2 ints; send 11 and 22; a third send (33) with timeout 0; receive one; send 33; receive the rest.
 * - Expected (FreeRTOS V11.2.0 xQueueSend / xQueueReceive: first in first out; errQUEUE_FULL when full and the timeout is 0):
 *   third send = errQUEUE_FULL, 2 items waiting, receives give 11, 22, 33 in order, a receive on the empty queue returns pdFALSE.
 * - Host twin: none (weaker target-only equivalent of the host `fake_queue_is_fifo_and_reports_full`).
 * @param c Case state.
 */
static void case_tgt_kernel_queue_fifo_full(tt_case_ctx_t *c)
{
    QueueHandle_t q = xQueueCreate(2, sizeof(int));
    if (q == NULL) { tt_block(c, "queue_not_created"); return; }
    int a = 11, b = 22, d = 33, out = 0;

    tt_check_eq_i32(c, "send_a", pdTRUE, xQueueSend(q, &a, 0));
    tt_check_eq_i32(c, "send_b", pdTRUE, xQueueSend(q, &b, 0));
    tt_check_eq_i32(c, "send_full", errQUEUE_FULL, xQueueSend(q, &d, 0));
    tt_check_eq_u32(c, "waiting", 2u, uxQueueMessagesWaiting(q));
    tt_check_eq_i32(c, "recv_1", pdTRUE, xQueueReceive(q, &out, 0));
    tt_check_eq_i32(c, "first_out", 11, out);
    tt_check_eq_i32(c, "send_d", pdTRUE, xQueueSend(q, &d, 0));
    tt_check_eq_i32(c, "recv_2", pdTRUE, xQueueReceive(q, &out, 0));
    tt_check_eq_i32(c, "second_out", 22, out);
    tt_check_eq_i32(c, "recv_3", pdTRUE, xQueueReceive(q, &out, 0));
    tt_check_eq_i32(c, "third_out", 33, out);
    tt_check_eq_i32(c, "recv_empty", pdFALSE, xQueueReceive(q, &out, 0));
    vQueueDelete(q);
}

/**
 * @brief Case "tgt_kernel_event_wait_clears": xEventGroupWaitBits returns the bits, clears them on exit, and times out on a missing bit.
 * @details
 * - Arrange: an event group; set 0x3 and wait for all of 0x3 with clear-on-exit and timeout 0; then set 0x1 and wait for all of 0x3 for 5 ticks.
 * - Expected (FreeRTOS V11.2.0 xEventGroupWaitBits): the first wait returns 0x3 (the value before clearing) and leaves 0; the second returns the
 *   current value 0x1, clears nothing, and takes 5 ticks (tolerance +-1 tick: the kernel tick is 1 ms and the call starts inside a tick).
 * - Host twin: none (weaker target-only equivalent of the host `fake_event_wait_returns_bits_and_clears`).
 * @param c Case state.
 */
static void case_tgt_kernel_event_wait_clears(tt_case_ctx_t *c)
{
    EventGroupHandle_t eg = xEventGroupCreate();
    if (eg == NULL) { tt_block(c, "event_group_not_created"); return; }

    xEventGroupSetBits(eg, 0x3u);
    tt_check_eq_u32(c, "satisfied_value", 0x3u, xEventGroupWaitBits(eg, 0x3u, pdTRUE, pdTRUE, 0));
    tt_check_eq_u32(c, "cleared", 0u, xEventGroupGetBits(eg));

    xEventGroupSetBits(eg, 0x1u);
    TickType_t t0 = xTaskGetTickCount();
    tt_check_eq_u32(c, "timeout_value", 0x1u, xEventGroupWaitBits(eg, 0x3u, pdTRUE, pdTRUE, 5));
    tt_check_near_u32(c, "timeout_ticks", 5u, 1u, (uint32_t)(xTaskGetTickCount() - t0));
    tt_check_eq_u32(c, "kept", 0x1u, xEventGroupGetBits(eg));
    vEventGroupDelete(eg);
}

/** @brief Case table of the suite. */
static const tt_case_t s_cases[] = {
    TT_CASE("wait_returns_zero_when_nothing_pending",    case_wait_returns_zero_when_nothing_pending,    TT_CTX_RUNNER, 0, "hdr:notifications.h", "test_wait_returns_zero_when_nothing_pending", "none", NULL),
    TT_CASE("wait_returns_pending_bits_and_drains_them", case_wait_returns_pending_bits_and_drains_them, TT_CTX_RUNNER, 0, "hdr:notifications.h", "test_wait_returns_pending_bits_and_drains_them", "none", NULL),
    TT_CASE("set_bits_notifications_accumulate",         case_set_bits_notifications_accumulate,         TT_CTX_RUNNER, 0, "FreeRTOS-V11.2.0:xTaskNotify", "test_set_bits_notifications_accumulate", "none", NULL),
    TT_CASE("global_pause_resume_bits_do_not_collide_with_task_bits", case_global_pause_resume_bits_do_not_collide_with_task_bits, TT_CTX_RUNNER, 0, "hdr:notifications.h", "test_global_pause_resume_bits_do_not_collide_with_task_bits", "none", NULL),
    TT_CASE("exit_state_group_mask_is_three_bits",       case_exit_state_group_mask_is_three_bits,       TT_CTX_RUNNER, 0, "hdr:notifications.h", "test_exit_state_group_mask_is_three_bits", "none", NULL),
    TT_CASE("tm_task_bits_equal_ack_event_bits",         case_tm_task_bits_equal_ack_event_bits,         TT_CTX_RUNNER, 0, "hdr:task_management.h", "test_tm_task_bits_equal_ack_event_bits", "none", NULL),
    TT_CASE("tgt_kernel_queue_fifo_full",                case_tgt_kernel_queue_fifo_full,                TT_CTX_RUNNER, 0, "FreeRTOS-V11.2.0:xQueueSend", "none", "none", NULL),
    TT_CASE("tgt_kernel_event_wait_clears",              case_tgt_kernel_event_wait_clears,              TT_CTX_RUNNER, 0, "FreeRTOS-V11.2.0:xEventGroupWaitBits", "none", "none", NULL),
};

/** @brief The suite: no regions, one shared boot, 3 host-only self-tests of the fake. */
const tt_suite_t tt_suite_notifications = { "notifications", 0u, false, s_cases, sizeof(s_cases) / sizeof(s_cases[0]), 3u };

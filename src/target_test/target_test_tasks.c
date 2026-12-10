/**
 * @file target_test_tasks.c
 * @brief Job-runner tasks (worker and OBC role) and stub subsystem tasks of the on-target test image (NOT flight software).
 *
 * @details
 * **Worker and OBC role.** Both are the same small task: it waits for a job on a queue, runs it
 * and gives a semaphore. The worker runs `TT_CTX_RUNNER` cases (the transceiver task's priority
 * and stack size, because the bug classes under test depend on that stack). The OBC role runs
 * `TT_CTX_OBC` cases with the OBC task's priority and stack; its handle is stored through
 * `main_tt_obc_handle_slot()`, so `obc_is_caller()` is true inside it and only inside it.
 * The supervisor (target_test.c) waits for a job with a timeout and kicks the IWDG meanwhile.
 *
 * **Stub tasks.** The seven subsystem task entries named in the task table (task_management.c)
 * are replaced at link time (`-Wl,--wrap=<name>_task`) by the stubs below. The task table, task
 * creation, notifications, pause/resume and health bits are the real ones; only the task bodies
 * are stubs (TS-8). A responsive stub does what a real subsystem task does at the top of its
 * loop: reads its notification with `wait_for_notification()`, calls `tm_check_pause()`, and
 * reports to the health monitor when it is not paused. An unresponsive stub only sleeps.
 * The OBDH row can run the real `obdh_task()` instead (`tt_stub_use_real_obdh()`).
 */

#include "tt_internal.h"
#include "target_test.h"
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"
#include "obc.h"
#include "task_management.h"
#include "notifications.h"
#include "health.h"
#include "obdh.h"

/** @brief Stack of the worker task, in words: the transceiver task's size. */
#define TT_WORKER_STACK TRANSCEIVER_STACK_SIZE
/** @brief Priority of the worker task: the transceiver task's. */
#define TT_WORKER_PRIORITY TRANSCEIVER_PRIORITY

/** @brief A job posted to a runner. */
typedef struct {
    tt_job_fn_t fn;    /**< Function to run. */
    void       *arg;   /**< Its argument. */
} tt_job_t;

/** @brief A runner: a task that executes jobs one at a time. */
typedef struct {
    QueueHandle_t     q;      /**< Job queue (one entry). */
    SemaphoreHandle_t done;   /**< Given after each job. */
    TaskHandle_t      h;      /**< The runner's task. */
} tt_runner_t;

/** @brief The worker runner (TT_CTX_RUNNER cases). */
static tt_runner_t s_worker;
/** @brief The OBC role runner (TT_CTX_OBC cases). */
static tt_runner_t s_obc;

/** @brief Per-row stub state: whether it answers the protocol. */
static volatile bool s_responsive[TM_TASK_COUNT];
/** @brief Per-row record of every notification bit received. */
static volatile uint32_t s_last[TM_TASK_COUNT];
/** @brief Per-row count of non-zero notification values received. */
static volatile uint32_t s_count[TM_TASK_COUNT];
/** @brief Per-row accumulator of the bits tm_check_pause() deferred. */
static uint32_t s_deferred[TM_TASK_COUNT];
/** @brief Per-row count of stub starts. */
static volatile uint32_t s_instances[TM_TASK_COUNT];
/** @brief Per-row result of tm_current_index() inside the last started stub. */
static volatile int s_index_seen[TM_TASK_COUNT] = { -2, -2, -2, -2, -2, -2, -2 };
/** @brief true: the OBDH row runs the real obdh_task(). */
static volatile bool s_real_obdh;

/** @brief Health bit of each row, indexed by tm_task_index_t. */
static const EventBits_t s_health_bit[TM_TASK_COUNT] = {
    [TM_IDX_PAYLOAD]     = HEALTH_BIT_PAYLOAD,
    [TM_IDX_EPS]         = HEALTH_BIT_EPS,
    [TM_IDX_COMMS]       = HEALTH_BIT_COMMS,
    [TM_IDX_ADCS]        = HEALTH_BIT_ADCS,
    [TM_IDX_OBDH]        = HEALTH_BIT_OBDH,
    [TM_IDX_TRANSCEIVER] = HEALTH_BIT_TRANSCEIVER,
    [TM_IDX_BEACON]      = HEALTH_BIT_BEACON,
};

/**
 * @brief Body of a runner task: runs jobs forever.
 * @param p The tt_runner_t of this task.
 */
static void runner_loop(void *p)
{
    tt_runner_t *r = (tt_runner_t *)p;
    tt_job_t j;
    for (;;) {
        if (xQueueReceive(r->q, &j, portMAX_DELAY) == pdTRUE) {
            j.fn(j.arg);
            (void)xSemaphoreGive(r->done);
        }
    }
}

/**
 * @brief Body of the OBC role task: starts the OBC services, then runs jobs.
 * @param p The tt_runner_t of this task.
 * @details Does what the first lines of the OBC task do (`obdh_queues_create()`, `health_init()`).
 * It never registers the IWDG with the health module: the harness owns the watchdog.
 */
static void obc_role_loop(void *p)
{
    (void)obdh_queues_create();
    health_init();
    runner_loop(p);
}

/**
 * @brief Creates the queue and semaphore of a runner.
 * @param r Runner to prepare.
 * @return true on success.
 */
static bool runner_prepare(tt_runner_t *r)
{
    r->q = xQueueCreate(1, sizeof(tt_job_t));
    r->done = xSemaphoreCreateBinary();
    return (r->q != NULL) && (r->done != NULL);
}

bool tt_tasks_init(void)
{
    for (unsigned i = 0; i < TM_TASK_COUNT; i++) { s_responsive[i] = true; }
    if (!runner_prepare(&s_worker) || !runner_prepare(&s_obc)) { return false; }
    return xTaskCreate(runner_loop, "TTWORK", TT_WORKER_STACK, &s_worker, TT_WORKER_PRIORITY, &s_worker.h) == pdPASS;
}

/**
 * @brief Posts a job to a runner and waits for it, refreshing the IWDG each 500 ms.
 * @param r          Runner.
 * @param fn         Job function.
 * @param arg        Its argument.
 * @param timeout_ms Time limit.
 * @return true if the job ended in time.
 */
static bool runner_run(tt_runner_t *r, tt_job_fn_t fn, void *arg, uint32_t timeout_ms)
{
    tt_job_t j = { fn, arg };
    (void)xSemaphoreTake(r->done, 0);   /* drop a stale completion */
    if (xQueueSend(r->q, &j, pdMS_TO_TICKS(1000)) != pdTRUE) { return false; }
    uint32_t waited = 0;
    while (waited < timeout_ms) {
        uint32_t step = (timeout_ms - waited > 500u) ? 500u : (timeout_ms - waited);
        if (xSemaphoreTake(r->done, pdMS_TO_TICKS(step)) == pdTRUE) { return true; }
        waited += step;
        tt_kick();
    }
    return false;
}

bool tt_run_in_worker(tt_job_fn_t fn, void *arg, uint32_t timeout_ms)
{
    return runner_run(&s_worker, fn, arg, timeout_ms);
}

bool tt_run_as_obc(tt_job_fn_t fn, void *arg, uint32_t timeout_ms)
{
    if (s_obc.h == NULL) {
        TaskHandle_t *slot = main_tt_obc_handle_slot();
        if (xTaskCreate(obc_role_loop, "OBC", OBC_STACK_SIZE, &s_obc, OBC_PRIORITY, slot) != pdPASS) {
            return false;
        }
        s_obc.h = *slot;
    }
    return runner_run(&s_obc, fn, arg, timeout_ms);
}

uint32_t tt_worker_stack_free_min(void)
{
    return (s_worker.h != NULL) ? (uint32_t)uxTaskGetStackHighWaterMark(s_worker.h) : 0u;
}

uint32_t tt_obc_stack_free_min(void)
{
    return (s_obc.h != NULL) ? (uint32_t)uxTaskGetStackHighWaterMark(s_obc.h) : 0u;
}

void tt_stub_set_responsive(unsigned row, bool responsive)
{
    if (row < TM_TASK_COUNT) { s_responsive[row] = responsive; }
}

uint32_t tt_stub_last_notification(unsigned row) { return (row < TM_TASK_COUNT) ? s_last[row] : 0u; }
uint32_t tt_stub_notify_count(unsigned row)      { return (row < TM_TASK_COUNT) ? s_count[row] : 0u; }
uint32_t tt_stub_deferred(unsigned row)          { return (row < TM_TASK_COUNT) ? s_deferred[row] : 0u; }
void     tt_stub_use_real_obdh(bool real)        { s_real_obdh = real; }
uint32_t tt_stub_instances(unsigned row)         { return (row < TM_TASK_COUNT) ? s_instances[row] : 0u; }
int      tt_stub_index_seen(unsigned row)        { return (row < TM_TASK_COUNT) ? s_index_seen[row] : -2; }

/**
 * @brief Body of a stub subsystem task (TS-8).
 * @param row Task table row of the task.
 * @details Responsive: reads the notification (5 ms wait), records it, runs the real
 * `tm_check_pause()`, and kicks the health bit of the row when not paused. Unresponsive: sleeps.
 */
static void stub_body(unsigned row)
{
    s_index_seen[row] = tm_current_index();
    s_instances[row]++;
    for (;;) {
        if (!s_responsive[row]) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        uint32_t n = wait_for_notification(pdMS_TO_TICKS(5));
        if (n != 0u) {
            s_last[row] |= n;
            s_count[row]++;
        }
        if (!tm_check_pause(n, &s_deferred[row])) {
            health_kick(s_health_bit[row]);
        }
    }
}

/** @brief Stub for payload_task(), linked in by `--wrap=payload_task`. @param p Unused. */
void __wrap_payload_task(void *p) { (void)p; stub_body(TM_IDX_PAYLOAD); }
/** @brief Stub for eps_task(). @param p Unused. */
void __wrap_eps_task(void *p) { (void)p; stub_body(TM_IDX_EPS); }
/** @brief Stub for comms_task(). @param p Unused. */
void __wrap_comms_task(void *p) { (void)p; stub_body(TM_IDX_COMMS); }
/** @brief Stub for adcs_task(). @param p Unused. */
void __wrap_adcs_task(void *p) { (void)p; stub_body(TM_IDX_ADCS); }
/** @brief Stub for transceiver_task(). @param p Unused. */
void __wrap_transceiver_task(void *p) { (void)p; stub_body(TM_IDX_TRANSCEIVER); }
/** @brief Stub for beacon_task(). @param p Unused. */
void __wrap_beacon_task(void *p) { (void)p; stub_body(TM_IDX_BEACON); }

/** @brief The real obdh_task() (linker `--wrap` alias). @param p Task parameter. */
void __real_obdh_task(void *p);
/**
 * @brief Stub for obdh_task(), or the real one if tt_stub_use_real_obdh(true) was called.
 * @param p Task parameter.
 */
void __wrap_obdh_task(void *p)
{
    if (s_real_obdh) {
        __real_obdh_task(p);
    }
    stub_body(TM_IDX_OBDH);
}

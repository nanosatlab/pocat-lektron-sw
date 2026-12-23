/**
 * @file test_radio_link.c
 * @brief Host tests for the steps shared by everything that drives the radio: waiting for its interrupt, sending one frame, passing a received one on.
 * @date 2026-12-23
 *
 * @details
 * **What is under test**
 * - src/subsystems/comms/radio_link.c: radio_link_wait_irq(),
 *   radio_link_transmit() and radio_link_forward(), used by the transceiver's
 *   main loop, saw.c and arq.c.
 *
 * **How it is built** (see test/CMakeLists.txt)
 * - radio_link.c is `#include`d below.
 * - The radio driver functions it calls and health_kick() are faked here.
 *
 * **Fake setup**
 * - The test task plays the transceiver task.
 * - `at(delay, bits)` scripts what happens while the code under test is
 *   blocked: each time it blocks, the next event moves the clock by `delay`
 *   and sends `bits` to the task. With no event left, the wait runs out.
 *   1 tick = 1 ms.
 *
 * Not covered here: the main loop of the transceiver task, which never
 * returns, and the radio itself.
 *
 * **How to run**
 * @code
 * docker run --rm -v "${PWD}:/app" pocat-tests test_radio_link
 * docker run --rm -v "${PWD}:/app" pocat-tests test_radio_link -f transmit
 * @endcode
 */
#include "unity.h"
#include "fake_rtos.h"
#include "pocat_test_main.h"

#include "radio_link.c"

#define RADIO  N_TRANSCEIVER_RADIO_IRQ_BIT

/* ---- Script: what happens while the code under test is blocked ---- */

#define EVENTS_MAX 8
static struct { TickType_t delay; uint32_t bits; } events[EVENTS_MAX];
static int events_n, events_done;

/** @brief Adds an event: @p delay ms after the previous one, @p bits are sent to the transceiver task. */
static void at(TickType_t delay, uint32_t bits)
{
    TEST_ASSERT_LESS_THAN_INT(EVENTS_MAX, events_n);
    events[events_n].delay = delay;
    events[events_n].bits  = bits;
    events_n++;
}

/** @brief Block hook: plays the next event. */
static void play_next_event(void)
{
    if (events_done == events_n) return;
    fake_rtos_advance_ticks(events[events_done].delay);
    xTaskNotify(fake_rtos_test_task(), events[events_done].bits, eSetBits);
    events_done++;
}

/* ---- Fakes of the radio driver and the health monitor ---- */

static int        standby_calls, start_tx_calls, clear_calls;
static int        events_done_at_start_tx;   /**< Events played before the frame went on air. */
static int16_t    start_tx_result;
static TickType_t last_kick, longest_gap;    /**< Longest time between two health reports. */
static int        kicks;

int16_t RadioLib_Standby(void) { standby_calls++; return RADIOLIB_ERR_NONE; }
void    RadioLib_ClearIrqFlags(uint32_t mask) { (void)mask; clear_calls++; }

int16_t RadioLib_StartTransmit(uint8_t *buf, uint16_t len)
{
    (void)buf; (void)len;
    start_tx_calls++;
    events_done_at_start_tx = events_done;
    return start_tx_result;
}

void health_kick(EventBits_t bit)
{
    TEST_ASSERT_EQUAL_HEX32(HEALTH_BIT_TRANSCEIVER, bit);
    TickType_t now = xTaskGetTickCount();
    if (kicks++ > 0 && now - last_kick > longest_gap) longest_gap = now - last_kick;
    last_kick = now;
}

/** @brief Sends bits to the transceiver task before the code under test runs. */
static void notify_before(uint32_t bits)
{
    xTaskNotify(fake_rtos_test_task(), bits, eSetBits);
}

/** @brief Checks that exactly @p bits are left for the main loop, and that it will see them at once. */
static void assert_left_pending(uint32_t bits)
{
    TEST_ASSERT_EQUAL_HEX32(bits, fake_rtos_notify_value(fake_rtos_test_task(), 0));
    TEST_ASSERT_EQUAL(bits != 0u, fake_rtos_notify_pending(fake_rtos_test_task(), 0));
}

/** @brief Fresh RTOS at tick 1000, an empty script and a radio that accepts every frame. */
void setUp(void)
{
    fake_rtos_reset();
    fake_rtos_set_block_hook(play_next_event);
    fake_rtos_set_tick(1000);
    events_n = events_done = 0;
    standby_calls = start_tx_calls = clear_calls = events_done_at_start_tx = 0;
    start_tx_result = RADIOLIB_ERR_NONE;
    kicks = 0;
    last_kick = longest_gap = 0;
}

/** @brief Checks that the RTOS fake is balanced. */
void tearDown(void)
{
    TEST_ASSERT_EQUAL_INT(0, fake_rtos_critical_depth());
    TEST_ASSERT_EQUAL_INT(0, fake_rtos_suspend_all_depth());
}

/* ---- radio_link_wait_irq() ---- */

/** @brief The radio interrupt ends the wait at once and is used up. */
void test_wait_ends_with_the_radio_interrupt(void)
{
    at(300, RADIO);

    TEST_ASSERT_TRUE(radio_link_wait_irq(5000));
    TEST_ASSERT_EQUAL_UINT32(1300, xTaskGetTickCount());
    assert_left_pending(0);
}

/**
 * @brief A frame to send and a pause that arrive during the wait do not end it, and the main loop still gets them.
 * @details Before the fix any notification ended the wait: the 30 s beacon
 * could cut the telemetry frame on air, and the ground received nothing.
 */
void test_other_notifications_do_not_end_the_wait(void)
{
    at(100, N_TRANSCEIVER_TX_READY_BIT);
    at(100, N_TASK_PAUSE);
    at(100, RADIO);

    TEST_ASSERT_TRUE(radio_link_wait_irq(5000));
    TEST_ASSERT_EQUAL_UINT32(1300, xTaskGetTickCount());
    assert_left_pending(N_TRANSCEIVER_TX_READY_BIT | N_TASK_PAUSE);
}

/** @brief Without an interrupt the wait lasts exactly as long as asked, whatever else arrives. */
void test_wait_without_interrupt_lasts_the_whole_time(void)
{
    at(700, N_TRANSCEIVER_TX_READY_BIT);

    TEST_ASSERT_FALSE(radio_link_wait_irq(5000));
    TEST_ASSERT_EQUAL_UINT32(6000, xTaskGetTickCount());
    assert_left_pending(N_TRANSCEIVER_TX_READY_BIT);
}

/** @brief The wait is right when the 32-bit tick count wraps in the middle of it (every 49.7 days). */
void test_wait_survives_the_tick_wrap(void)
{
    fake_rtos_set_tick((TickType_t)0u - 1000u);

    TEST_ASSERT_FALSE(radio_link_wait_irq(5000));
    TEST_ASSERT_EQUAL_UINT32(4000, xTaskGetTickCount());
}

/**
 * @brief A long wait keeps reporting health, more often than the health monitor asks.
 * @details Before the fix a telemetry frame that the ground did not
 * acknowledge kept the task silent for more than 5 s: the health monitor
 * deleted it in the middle of the exchange.
 */
void test_long_wait_keeps_reporting_health(void)
{
    TEST_ASSERT_FALSE(radio_link_wait_irq(20000));
    TEST_ASSERT_LESS_THAN_UINT32(HEALTH_PERIOD_MS, longest_gap);
    TEST_ASSERT_LESS_THAN_UINT32(HEALTH_PERIOD_MS, xTaskGetTickCount() - last_kick);
}

/** @brief A wait of 0 discards an interrupt already pending and nothing else. */
void test_zero_wait_discards_only_a_stale_interrupt(void)
{
    notify_before(RADIO | N_TRANSCEIVER_ARQ_DL_BIT);

    (void)radio_link_wait_irq(0);
    TEST_ASSERT_EQUAL_UINT32(1000, xTaskGetTickCount());
    assert_left_pending(N_TRANSCEIVER_ARQ_DL_BIT);
}

/* ---- radio_link_transmit() ---- */

static const uint8_t FRAME[4] = { 1, 2, 3, 4 };

/** @brief A frame is sent from standby and reported once TX_DONE arrives. */
void test_transmit_returns_at_tx_done(void)
{
    at(279, RADIO);

    TEST_ASSERT_TRUE(radio_link_transmit(FRAME, sizeof(FRAME)));
    TEST_ASSERT_EQUAL_UINT32(1279, xTaskGetTickCount());
    TEST_ASSERT_EQUAL_INT(1, standby_calls);
    TEST_ASSERT_EQUAL_INT(1, start_tx_calls);
    TEST_ASSERT_EQUAL_INT(1, clear_calls);
}

/**
 * @brief The interrupt left by the channel check is not taken for the TX_DONE of the frame.
 * @details cad_precheck() leaves CAD_DONE pending. Taking it for TX_DONE would
 * start the receiver while the frame is still going out.
 */
void test_transmit_ignores_an_interrupt_from_before_the_frame(void)
{
    notify_before(RADIO);
    at(279, RADIO);

    TEST_ASSERT_TRUE(radio_link_transmit(FRAME, sizeof(FRAME)));
    TEST_ASSERT_EQUAL_INT(0, events_done_at_start_tx);
    TEST_ASSERT_EQUAL_UINT32(1279, xTaskGetTickCount());
}

/** @brief A beacon that becomes due while a frame is on air does not cut it. */
void test_transmit_is_not_cut_by_another_frame_to_send(void)
{
    at(107, N_TRANSCEIVER_TX_READY_BIT);
    at(172, RADIO);

    TEST_ASSERT_TRUE(radio_link_transmit(FRAME, sizeof(FRAME)));
    TEST_ASSERT_EQUAL_UINT32(1279, xTaskGetTickCount());
    assert_left_pending(N_TRANSCEIVER_TX_READY_BIT);
}

/** @brief A frame whose TX_DONE never comes is reported as not sent, after a bounded time. */
void test_transmit_without_tx_done_fails(void)
{
    TEST_ASSERT_FALSE(radio_link_transmit(FRAME, sizeof(FRAME)));
    TEST_ASSERT_EQUAL_UINT32(1000 + TX_DONE_TIMEOUT_MS, xTaskGetTickCount());
}

/** @brief A frame the radio refuses fails at once: there is no TX_DONE to wait for. */
void test_transmit_of_a_refused_frame_fails_at_once(void)
{
    start_tx_result = -1;

    TEST_ASSERT_FALSE(radio_link_transmit(FRAME, sizeof(FRAME)));
    TEST_ASSERT_EQUAL_UINT32(1000, xTaskGetTickCount());
}

/* ---- radio_link_forward() ---- */

/** @brief A telecommand reaches COMMS whole, with its RSSI and SNR. */
void test_forward_passes_a_telecommand_on(void)
{
    QueueHandle_t q = xQueueCreate(COMMS_QUEUE_LEN, sizeof(RxAirFrame_t));
    AirFrame_t f = { .type = AIR_TC, .seq = 7, .len = 2, .payload = { AIR_BODY_VER, TC_PING } };
    RxAirFrame_t got;

    radio_link_forward(q, &f, -101, -6);

    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(q, &got, 0));
    TEST_ASSERT_EQUAL_MEMORY(&f, &got.air, sizeof(f));
    TEST_ASSERT_EQUAL_INT16(-101, got.rssi);
    TEST_ASSERT_EQUAL_INT8(-6, got.snr);
}

/**
 * @brief A late ACK or NACK goes nowhere.
 * @details The second body byte of an ACK is the sequence number it
 * acknowledges, and in a telecommand that byte is the command. Before the fix
 * COMMS ran a late ACK of frame 3 as telecommand 3, a state change.
 */
void test_forward_drops_ack_and_nack(void)
{
    QueueHandle_t q = xQueueCreate(COMMS_QUEUE_LEN, sizeof(RxAirFrame_t));
    AirFrame_t f = { .type = AIR_ACK, .len = 3, .payload = { AIR_TM, 3, 0 } };
    RxAirFrame_t got;

    radio_link_forward(q, &f, -80, 5);
    f.type = AIR_NACK;
    radio_link_forward(q, &f, -80, 5);

    TEST_ASSERT_EQUAL(pdFALSE, xQueueReceive(q, &got, 0));
}

/** @brief Without a queue the frame is dropped; with a full one the task does not wait for room. */
void test_forward_never_blocks(void)
{
    QueueHandle_t q = xQueueCreate(1, sizeof(RxAirFrame_t));
    AirFrame_t f = { .type = AIR_TC, .len = 2 };

    radio_link_forward(NULL, &f, 0, 0);
    radio_link_forward(q, &f, 0, 0);
    radio_link_forward(q, &f, 0, 0);

    TEST_ASSERT_EQUAL_UINT32(1000, xTaskGetTickCount());
}

/** @brief Runs the suite. */
int main(int argc, char **argv)
{
    if (pocat_parse_args(argc, argv) != 0) return 1;
    POCAT_BEGIN();
    POCAT_RUN_TEST(test_wait_ends_with_the_radio_interrupt);
    POCAT_RUN_TEST(test_other_notifications_do_not_end_the_wait);
    POCAT_RUN_TEST(test_wait_without_interrupt_lasts_the_whole_time);
    POCAT_RUN_TEST(test_wait_survives_the_tick_wrap);
    POCAT_RUN_TEST(test_long_wait_keeps_reporting_health);
    POCAT_RUN_TEST(test_zero_wait_discards_only_a_stale_interrupt);
    POCAT_RUN_TEST(test_transmit_returns_at_tx_done);
    POCAT_RUN_TEST(test_transmit_ignores_an_interrupt_from_before_the_frame);
    POCAT_RUN_TEST(test_transmit_is_not_cut_by_another_frame_to_send);
    POCAT_RUN_TEST(test_transmit_without_tx_done_fails);
    POCAT_RUN_TEST(test_transmit_of_a_refused_frame_fails_at_once);
    POCAT_RUN_TEST(test_forward_passes_a_telecommand_on);
    POCAT_RUN_TEST(test_forward_drops_ack_and_nack);
    POCAT_RUN_TEST(test_forward_never_blocks);
    return POCAT_END();
}

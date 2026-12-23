#include "FreeRTOS.h"
#include "task.h"
#include "transceiver.h"
#include "comms.h"
#include "frame.h"
#include "dedup.h"
#include "cad.h"
#include "saw.h"
#include "arq.h"
#include "lora_cfg.h"
#include "radio_link.h"
#include "radiolib_wrapper.h"
#include "health.h"
#include "notifications.h"
#include "task_management.h"
#include "types.h"
#include <stdbool.h>
#include <stdio.h>

#define RADIO_RETRY_MS  2000u    /* between two attempts to start the radio */
#define RADIO_GIVE_UP_MS 600000u /* without a radio for this long, the watchdog resets the board */
#define RX_REARM_MS     30000u   /* an idle receiver is restarted this often, in case an interrupt was lost; the beacon does it as often */

_Static_assert(AIR_ACK_FRAME_LEN <= DEDUP_ACK_MAX, "the dedup ring must keep a whole ACK");

static DedupRing_t s_dedup;
static bool s_lora_cfg_ready = false;   /**< Set once per boot: a task restarted by the health monitor keeps the LoRa config the ground set. */
static bool s_rx_armed;                 /**< The receiver runs, and the radio has not been used for anything else since. */
static TickType_t s_rx_armed_at;        /**< When it was started. */
static bool s_radio_down;               /**< The last attempt to start the radio failed. Kept over a restart of the task. */
static TickType_t s_radio_down_since;   /**< When the first of those attempts failed. */

/**
 * @brief Starts the radio with the active LoRa config, trying until it answers.
 *
 * The rest of the satellite works on meanwhile. After RADIO_GIVE_UP_MS without
 * a radio, health is no longer reported: the health monitor restarts this task
 * and the watchdog resets the board, the last thing that could bring the radio
 * back.
 */
static void start_radio(void)
{
    while (RadioLib_Init() != 0) {
        printf("TRX: radio init failed, next try in %u ms\r\n", (unsigned)RADIO_RETRY_MS);

        if (!s_radio_down) {
            s_radio_down       = true;
            s_radio_down_since = xTaskGetTickCount();
        }
        if (xTaskGetTickCount() - s_radio_down_since < pdMS_TO_TICKS(RADIO_GIVE_UP_MS)) {
            health_kick(HEALTH_BIT_TRANSCEIVER);
        }

        uint32_t notif = 0;
        xTaskNotifyWait(0, N_TASK_PAUSE | N_TASK_RESUME, &notif, pdMS_TO_TICKS(RADIO_RETRY_MS));
        (void)tm_check_pause(notif, NULL);   /* the OBC still gets its answer */
    }

    s_radio_down = false;
    lora_cfg_apply_active();
    RadioLib_SetIrqTask(xTaskGetCurrentTaskHandle());
}

/**
 * @brief Starts the receiver.
 *
 * A radio that refuses has failed or lost its settings, so it is started again
 * from the beginning. If it still refuses, the next pass of the main loop tries
 * again.
 */
static void arm_receiver(void)
{
    s_rx_armed = (RadioLib_StartReceive(lora_cfg_active_preamble()) == RADIOLIB_ERR_NONE);
    if (!s_rx_armed) {
        start_radio();
        s_rx_armed = (RadioLib_StartReceive(lora_cfg_active_preamble()) == RADIOLIB_ERR_NONE);
    }
    s_rx_armed_at = xTaskGetTickCount();
}

void transceiver_task(void *pv_parameters)
{
    (void)pv_parameters;

    dedup_init(&s_dedup);
    if (!s_lora_cfg_ready) {
        lora_cfg_init();
        s_lora_cfg_ready = true;
    }

    start_radio();
    arm_receiver();

    for (;;) {
        uint32_t notif = 0;
        xTaskNotifyWait(0,
                        N_TRANSCEIVER_RADIO_IRQ_BIT | N_TRANSCEIVER_TX_READY_BIT |
                        N_TRANSCEIVER_ARQ_DL_BIT |
                        N_TASK_PAUSE | N_TASK_RESUME,
                        &notif, pdMS_TO_TICKS(1000));

        if (tm_check_pause(notif, NULL)) {
            s_rx_armed = false;   /* a frame received while paused leaves the radio in standby */
            continue;
        }

        /* Read on every pass: COMMS makes its queues when it starts, which can
         * be after this task, and makes new ones when it is restarted. */
        QueueHandle_t rx_q = comms_get_rx_queue();
        QueueHandle_t tx_q = comms_get_tx_queue();

        if (notif & (N_TRANSCEIVER_RADIO_IRQ_BIT | N_TRANSCEIVER_TX_READY_BIT |
                     N_TRANSCEIVER_ARQ_DL_BIT)) {
            s_rx_armed = false;   /* everything below uses the radio */
        }

        if (notif & N_TRANSCEIVER_RADIO_IRQ_BIT) {
            uint32_t irq = RadioLib_GetIrqFlags();
            RadioLib_ClearIrqFlags(RADIOLIB_SX126X_IRQ_ALL);

            if (irq & RADIOLIB_SX126X_IRQ_RX_DONE) {
                uint8_t raw_buf[AIR_FRAME_MAX];
                uint16_t raw_len = 0;
                int16_t rssi = 0;
                int8_t  snr  = 0;

                int16_t st = RadioLib_ReadRxData(raw_buf, AIR_FRAME_MAX,
                                                 &raw_len, &rssi, &snr);
                printf("TRX: RX done, st=%d, len=%d, rssi=%d, snr=%d\r\n",
                       (int)st, (int)raw_len, (int)rssi, (int)snr);
                if (st == RADIOLIB_ERR_NONE && raw_len >= AIR_FRAME_HDR) {
                    AirFrame_t frame;
                    if (air_decode(raw_buf, (uint8_t)raw_len, &frame) == 0) {
                        /* §9.1: a valid RX at new params confirms the link
                         * and disarms any pending revert. */
                        lora_cfg_notify_rx();

                        if (frame.flags & AIR_FLAG_REQUIRES_ACK) {
                            const uint8_t *cached_ack = NULL;
                            uint8_t cached_len = 0;

                            if (dedup_check(&s_dedup, frame.type, frame.seq,
                                            &cached_ack, &cached_len)) {
                                /* Retransmit the cached ACK/NACK */
                                radio_link_transmit(cached_ack, cached_len);
                                goto next_event;
                            }

                            /* Build and send fresh ACK (NACK for unknown type handled by comms) */
                            uint8_t ack_buf[AIR_ACK_FRAME_LEN];
                            uint8_t ack_len = air_encode_ack(ack_buf,
                                                             comms_next_seq(),
                                                             frame.type,
                                                             frame.seq);
                            dedup_add(&s_dedup, frame.type, frame.seq,
                                      ack_buf, ack_len);
                            radio_link_transmit(ack_buf, ack_len);
                        }

                        radio_link_forward(rx_q, &frame, rssi, snr);
                    }
                }
            }
        }

next_event:
        if (notif & N_TRANSCEIVER_ARQ_DL_BIT) {
            /* Run the ARQ DL session loop. Blocks in the transceiver task
             * context so it has direct radio access (same as saw_send). */
            arq_run_dl(rx_q);
        }

        if (notif & N_TRANSCEIVER_TX_READY_BIT) {
            TxQueueEntry_t entry;
            while (xQueueReceive(tx_q, &entry, 0) == pdTRUE) {
                if (!entry.needs_ack) {
                    if (cad_precheck() == CAD_RESULT_FREE) {
                        radio_link_transmit(entry.frame, entry.frame_len);
                    } else {
                        printf("TRX: CAD giveup (fire-and-forget)\r\n");
                    }
                } else {
                    saw_result_t r = saw_send(entry.frame, entry.frame_len,
                                              entry.frame[3], entry.frame[1],
                                              rx_q);
                    if (r != SAW_OK) {
                        printf("TRX: SAW result %d\r\n", (int)r);
                    }
                }
                printf("TRX: TX done, len=%d\r\n", (int)entry.frame_len);
            }
        }

        /* §9.1: between RX/TX cycles, apply any pending LoRa config commit
         * or auto-revert. lora_cfg_tick() owns the SPI swap so we just
         * re-arm RX with the (potentially new) preamble. */
        if (lora_cfg_tick()) {
            s_rx_armed = false;
        }

        /* Restarting the receiver loses the frame it is receiving, so an idle
         * pass through this loop leaves it alone. */
        if (!s_rx_armed || xTaskGetTickCount() - s_rx_armed_at >= pdMS_TO_TICKS(RX_REARM_MS)) {
            arm_receiver();
        }
        health_kick(HEALTH_BIT_TRANSCEIVER);
    }
}

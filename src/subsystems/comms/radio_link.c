/**
 * @file radio_link.c
 * @brief Steps shared by everything that drives the radio (radio_link.h).
 * @date 2026-12-23
 */

#include "radio_link.h"
#include "comms.h"
#include "health.h"
#include "notifications.h"
#include "radiolib_wrapper.h"

#include "FreeRTOS.h"
#include "task.h"

#include <stdio.h>

#define TX_DONE_TIMEOUT_MS  5000u
#define HEALTH_KICK_MS      2000u   /* longest sleep between two health reports */

_Static_assert(HEALTH_KICK_MS < HEALTH_PERIOD_MS, "a task waiting for the radio must not look dead to the health monitor");

bool radio_link_wait_irq(TickType_t ticks)
{
    const TickType_t start = xTaskGetTickCount();
    TickType_t left = ticks;
    bool fired = false;
    bool others = false;

    for (;;) {
        health_kick(HEALTH_BIT_TRANSCEIVER);

        uint32_t bits = 0;
        TickType_t slice = (left < pdMS_TO_TICKS(HEALTH_KICK_MS)) ? left : pdMS_TO_TICKS(HEALTH_KICK_MS);
        if (xTaskNotifyWait(0, N_TRANSCEIVER_RADIO_IRQ_BIT, &bits, slice) == pdTRUE) {
            fired  = (bits & N_TRANSCEIVER_RADIO_IRQ_BIT) != 0u;
            others = others || ((bits & ~N_TRANSCEIVER_RADIO_IRQ_BIT) != 0u);
        }

        TickType_t elapsed = xTaskGetTickCount() - start;
        if (fired || elapsed >= ticks) {
            break;
        }
        left = ticks - elapsed;
    }

    if (others) {
        /* Their bits are still set, but reading them ended their "pending"
         * state: set it again, or the main loop would only see them later. */
        (void)xTaskNotify(xTaskGetCurrentTaskHandle(), 0, eNoAction);
    }
    return fired;
}

bool radio_link_transmit(const uint8_t *frame, uint8_t len)
{
    RadioLib_Standby();
    /* An interrupt from before this frame (CAD_DONE from cad_precheck) must
     * not be taken for its TX_DONE. */
    (void)radio_link_wait_irq(0);

    int16_t state = RadioLib_StartTransmit((uint8_t *)frame, len);
    if (state != RADIOLIB_ERR_NONE) {
        printf("TRX: the radio refused a frame, state=%d\r\n", (int)state);
        return false;
    }

    bool sent = radio_link_wait_irq(pdMS_TO_TICKS(TX_DONE_TIMEOUT_MS));
    RadioLib_ClearIrqFlags(RADIOLIB_SX126X_IRQ_ALL);
    if (!sent) {
        printf("TRX: no TX_DONE after %u ms\r\n", (unsigned)TX_DONE_TIMEOUT_MS);
    }
    return sent;
}

void radio_link_forward(QueueHandle_t rx_q, const AirFrame_t *frame, int16_t rssi, int8_t snr)
{
    if (rx_q == NULL || frame->type == AIR_ACK || frame->type == AIR_NACK) {
        return;
    }

    RxAirFrame_t pkt;
    pkt.air  = *frame;
    pkt.rssi = rssi;
    pkt.snr  = snr;
    xQueueSend(rx_q, &pkt, 0);
}

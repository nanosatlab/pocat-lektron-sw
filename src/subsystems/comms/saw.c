#include "saw.h"
#include "timing.h"
#include "frame.h"
#include "cad.h"
#include "lora_cfg.h"
#include "radio_link.h"
#include "radiolib_wrapper.h"
#include "comms.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>
#include <stdint.h>

saw_result_t saw_send(const uint8_t *frame, uint8_t frame_len,
                      uint8_t own_seq, uint8_t own_type,
                      QueueHandle_t rx_q)
{
    (void)own_type;

    if (cad_precheck() == CAD_RESULT_GIVEUP) {
        return SAW_CAD_FAIL;
    }

    uint8_t tmp_frame[AIR_FRAME_MAX];
    memcpy(tmp_frame, frame, frame_len);

    uint32_t timeout_ms = ack_timeout_ms(frame_len);

    for (uint8_t attempt = 0; attempt <= SAW_MAX_RETX; attempt++) {
        /* Mark retransmissions */
        if (attempt > 0) {
            tmp_frame[2] |= AIR_FLAG_IS_RETX;
            printf("SAW: retransmission attempt %u\r\n", (unsigned)attempt);
        }

        radio_link_transmit(tmp_frame, frame_len);
        RadioLib_StartReceive(lora_cfg_active_preamble());

        TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);

        for (;;) {
            TickType_t now = xTaskGetTickCount();
            TickType_t remaining = (deadline > now) ? (deadline - now) : 0u;
            if (remaining == 0u || !radio_link_wait_irq(remaining)) {
                break;
            }

            uint32_t irq = RadioLib_GetIrqFlags();
            RadioLib_ClearIrqFlags(RADIOLIB_SX126X_IRQ_ALL);

            if (!(irq & RADIOLIB_SX126X_IRQ_RX_DONE)) {
                continue;
            }

            uint8_t raw_buf[AIR_FRAME_MAX];
            uint16_t raw_len = 0;
            int16_t rssi = 0;
            int8_t  snr  = 0;
            int16_t st = RadioLib_ReadRxData(raw_buf, AIR_FRAME_MAX, &raw_len, &rssi, &snr);
            if (st != RADIOLIB_ERR_NONE || raw_len == 0) {
                RadioLib_StartReceive(lora_cfg_active_preamble());
                continue;
            }

            AirFrame_t decoded;
            if (air_decode(raw_buf, (uint8_t)raw_len, &decoded) != 0) {
                RadioLib_StartReceive(lora_cfg_active_preamble());
                continue;
            }

            if (decoded.type == AIR_ACK && decoded.len >= 2 &&
                decoded.payload[1] == own_seq) {
                return SAW_OK;
            }

            if (decoded.type == AIR_NACK && decoded.len >= 2 &&
                decoded.payload[1] == own_seq) {
                return SAW_NACKED;
            }

            /* Non-matching frame — forward to comms and keep waiting */
            if (rx_q != NULL) {
                RxAirFrame_t pkt;
                pkt.air  = decoded;
                pkt.rssi = rssi;
                pkt.snr  = snr;
                xQueueSend(rx_q, &pkt, 0);
            }
            RadioLib_StartReceive(lora_cfg_active_preamble());
        }
        /* Timeout on this attempt — loop for retransmit if attempts remain */
    }

    return SAW_TIMEOUT;
}

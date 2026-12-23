#ifdef RADIO_MOCK

/**
 * @file radiolib_wrapper_mock.c
 * @brief Stand-in for the radio, to run the firmware on a board without an SX1262.
 *
 * @details Built instead of radiolib_wrapper.cpp with `build.sh --mock`
 * (CMake option RADIO_MOCK). It implements radiolib_wrapper.h:
 * - a frame to send is printed on the debug console and is on air for its real
 *   time (lora_toa_ms()); then the transceiver task gets the notification that
 *   the radio's interrupt would give it. Anything that takes the radio out of
 *   transmission before that cuts the frame, as on the SX1262;
 * - the channel is always free;
 * - nothing is ever received.
 */

#include "radiolib_wrapper.h"
#include "notifications.h"
#include "timing.h"
#include "FreeRTOS.h"
#include "task.h"
#include "timers.h"
#include <stdio.h>

static TaskHandle_t      s_irq_task;    /**< Task that the radio's interrupt notifies. */
static TimerHandle_t     s_air_timer;   /**< Runs while a frame is on air. */
static volatile uint32_t s_irq_flags;   /**< The radio's interrupt flags (RADIOLIB_SX126X_IRQ_*). */

/** @brief The frame on air has been sent whole: raises TX_DONE, as DIO1 does. */
static void frame_sent(TimerHandle_t timer)
{
    (void)timer;
    s_irq_flags |= RADIOLIB_SX126X_IRQ_TX_DONE;
    if (s_irq_task != NULL) {
        xTaskNotify(s_irq_task, N_TRANSCEIVER_RADIO_IRQ_BIT, eSetBits);
    }
}

/** @brief Takes the radio out of transmission. A frame still on air is cut and never raises TX_DONE. */
static void leave_tx(void)
{
    if (s_air_timer != NULL) {
        if (xTimerIsTimerActive(s_air_timer) != pdFALSE) {
            printf("[RADIO MOCK] frame CUT: it was still on air\r\n");
        }
        xTimerStop(s_air_timer, portMAX_DELAY);
    }
}

static const char *bw_str(uint8_t bw_code)
{
    switch (bw_code) {
        case 0: return "125 kHz";
        case 1: return "250 kHz";
        case 2: return "500 kHz";
        default: return "?";
    }
}

int16_t RadioLib_Init(void)
{
    if (s_air_timer == NULL) {
        s_air_timer = xTimerCreate("MockTx", 1, pdFALSE, NULL, frame_sent);
        if (s_air_timer == NULL) {
            return RADIOLIB_ERR_UNKNOWN;
        }
    }
    leave_tx();
    s_irq_flags = RADIOLIB_SX126X_IRQ_NONE;
    printf("[RADIO MOCK] no radio on this board: frames are printed, nothing is received\r\n");
    return RADIOLIB_ERR_NONE;
}

void RadioLib_SetChannel(uint32_t freq)
{
    printf("[RADIO MOCK] channel %lu Hz\r\n", (unsigned long)freq);
}

void RadioLib_SetTxConfig(uint8_t sf, uint8_t cr, int8_t power,
                          uint8_t bw_code, int iqInverted,
                          int crcOn, uint16_t preambleLen)
{
    printf("[RADIO MOCK] TX config: SF%u CR4/%u %d dBm %s IQ=%d CRC=%d preamble=%u\r\n",
           sf, cr + 4u, (int)power, bw_str(bw_code), iqInverted, crcOn, preambleLen);
}

void RadioLib_SetRxConfig(uint8_t sf, uint8_t cr, uint8_t bw_code,
                          int iqInverted, int crcOn, uint16_t preambleLen)
{
    printf("[RADIO MOCK] RX config: SF%u CR4/%u %s IQ=%d CRC=%d preamble=%u\r\n",
           sf, cr + 4u, bw_str(bw_code), iqInverted, crcOn, preambleLen);
}

void RadioLib_SetIrqTask(void *handle)
{
    s_irq_task = (TaskHandle_t)handle;
}

int16_t RadioLib_StartTransmit(uint8_t *buf, uint16_t len)
{
    uint32_t air_ms = lora_toa_ms(len);

    leave_tx();
    s_irq_flags = RADIOLIB_SX126X_IRQ_NONE;

    printf("[RADIO MOCK] TX %u bytes, %lu ms on air:", len, (unsigned long)air_ms);
    for (uint16_t i = 0; i < len; i++) {
        printf(" %02X", buf[i]);
    }
    printf("\r\n");

    /* Changing the period also starts the timer. */
    BaseType_t started = xTimerChangePeriod(s_air_timer, pdMS_TO_TICKS(air_ms) + 1u, portMAX_DELAY);
    return (started == pdPASS) ? RADIOLIB_ERR_NONE : RADIOLIB_ERR_UNKNOWN;
}

int16_t RadioLib_Transmit(uint8_t *buf, uint16_t len)
{
    int16_t st = RadioLib_StartTransmit(buf, len);
    while (st == RADIOLIB_ERR_NONE && (s_irq_flags & RADIOLIB_SX126X_IRQ_TX_DONE) == 0u) {
        vTaskDelay(1);
    }
    return st;
}

int16_t RadioLib_StartReceive(uint16_t preambleLen)
{
    (void)preambleLen;
    leave_tx();
    s_irq_flags = RADIOLIB_SX126X_IRQ_NONE;
    return RADIOLIB_ERR_NONE;
}

int16_t RadioLib_Standby(void)
{
    leave_tx();
    return RADIOLIB_ERR_NONE;
}

int16_t RadioLib_Sleep(void)
{
    return RadioLib_Standby();
}

int16_t RadioLib_ScanChannel(void)
{
    leave_tx();
    return RADIOLIB_CHANNEL_FREE;
}

uint32_t RadioLib_GetIrqFlags(void)
{
    return s_irq_flags;
}

void RadioLib_ClearIrqFlags(uint32_t mask)
{
    taskENTER_CRITICAL();
    s_irq_flags &= ~mask;
    taskEXIT_CRITICAL();
}

void RadioLib_IrqProcess(void)
{
}

/* ---- Reception: every call ends as if nothing had been on air ---- */

int16_t RadioLib_ReadRxData(uint8_t *outBuf, uint16_t bufSize,
                            uint16_t *outLen, int16_t *outRssi, int8_t *outSnr)
{
    (void)outBuf; (void)bufSize; (void)outLen; (void)outRssi; (void)outSnr;
    return RADIOLIB_ERR_RX_TIMEOUT;
}

int16_t RadioLib_Receive(uint32_t timeoutMs, uint8_t *outBuf, uint16_t bufSize,
                         uint16_t *outLen, int16_t *outRssi, int8_t *outSnr)
{
    leave_tx();
    vTaskDelay(pdMS_TO_TICKS(timeoutMs));
    return RadioLib_ReadRxData(outBuf, bufSize, outLen, outRssi, outSnr);
}

int16_t RadioLib_CadReceive(uint32_t cadTimeoutMs, uint32_t rxTimeoutMs,
                            uint8_t *outBuf, uint16_t bufSize,
                            uint16_t *outLen, int16_t *outRssi, int8_t *outSnr)
{
    (void)rxTimeoutMs;
    (void)RadioLib_Receive(cadTimeoutMs, outBuf, bufSize, outLen, outRssi, outSnr);
    return RADIOLIB_CHANNEL_FREE;
}

int16_t RadioLib_DutyCycleReceive(uint32_t listenMs, uint16_t preambleLen,
                                  uint8_t *outBuf, uint16_t bufSize,
                                  uint16_t *outLen, int16_t *outRssi, int8_t *outSnr)
{
    (void)preambleLen;
    return RadioLib_Receive(listenMs, outBuf, bufSize, outLen, outRssi, outSnr);
}

#endif /* RADIO_MOCK */

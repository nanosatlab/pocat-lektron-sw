/**
 * @file radio_link.h
 * @brief Steps shared by everything that drives the radio: wait for its interrupt, send one frame, pass a received frame on.
 * @date 2026-12-23
 *
 * The main loop (transceiver.c), the stop-and-wait sender (saw.c) and the ARQ
 * downlink (arq.c) all run in the transceiver task. Only that task may call
 * these functions.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "FreeRTOS.h"
#include "queue.h"
#include "frame.h"

/**
 * @brief Waits for the radio interrupt (DIO1).
 *
 * Only that interrupt ends the wait. Any other notification that arrives
 * meanwhile (a frame to send, a pause) stays pending for the main loop of the
 * transceiver task. The task keeps reporting its health while it waits.
 *
 * @param ticks Longest wait. 0 only discards an interrupt that is already pending.
 * @return true if the interrupt arrived; false if the time ran out.
 */
bool radio_link_wait_irq(TickType_t ticks);

/**
 * @brief Sends one frame and waits until the radio has transmitted all of it.
 *
 * Leaves the radio in standby: the caller starts the receiver again.
 *
 * @param frame Encoded frame.
 * @param len   Its length in bytes.
 * @return true once it is transmitted; false if the radio refused it or did not finish in time.
 */
bool radio_link_transmit(const uint8_t *frame, uint8_t len);

/**
 * @brief Passes a received frame on to COMMS.
 *
 * ACK and NACK frames are dropped: they only concern the exchange that waits
 * for them, and one that comes late concerns nobody.
 *
 * @param rx_q  RX queue of COMMS; NULL drops the frame.
 * @param frame Decoded frame.
 * @param rssi  Its RSSI in dBm.
 * @param snr   Its SNR in dB.
 */
void radio_link_forward(QueueHandle_t rx_q, const AirFrame_t *frame, int16_t rssi, int8_t snr);

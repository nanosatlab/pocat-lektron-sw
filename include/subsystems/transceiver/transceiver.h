/**
 * @file transceiver.h
 * @brief Interrupt-driven RF transceiver task with link-layer ACK and ARQ.
 *
 * Handles all RadioLib hardware operations (RX/TX) driven by DIO1 hardware
 * interrupts, plus link-layer reliability:
 *
 * - On RX_DONE: reads and authenticates the frame, sends a link-layer ACK if
 *   it asks for one, and passes it on to comms_task via rx_queue. ACK and
 *   NACK frames are not passed on.
 * - On TX_READY: drains tx_queue. A frame with needs_ack set goes through
 *   stop-and-wait (saw.c); the others are sent once.
 * - On ARQ_DL: runs a downlink session (arq.c).
 * - Otherwise the receiver runs undisturbed: it is restarted after the radio
 *   has been used, after a LoRa config change, and every 30 s when idle.
 * - A radio that does not start, or stops answering later on, is started
 *   again every 2 s. After 10 minutes without a radio the watchdog resets the
 *   board.
 */

#pragma once

/**
 * @brief Transceiver FreeRTOS task entry point.
 * @param pv_parameters Task parameter provided by xTaskCreate(); currently unused.
 */
void transceiver_task(void *pv_parameters);

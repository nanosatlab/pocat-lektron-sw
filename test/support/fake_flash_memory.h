/**
 * @file fake_flash_memory.h
 * @brief RAM copy of the HT flash region, with operation counters and power-cut injection, for test_ht_handling.
 * @note Modified on 2026-11-25: sized from FLASH_HT_SIZE of flash_map.h (64 KB) instead of the old 8 KB stub.
 *
 * @details
 * Index 0 of `fake_flash_memory[]` is offset 0 of `FLASH_REGION_HT`, i.e. the
 * same offset ht_handling.c passes to the OBDH requests.
 */
#ifndef FAKE_FLASH_MEMORY_H
#define FAKE_FLASH_MEMORY_H
#include <stdint.h>
#include <stdbool.h>
#include "flash.h"   /* stubs_project/flash.h: FLASH_HT_SIZE, FLASH_PAGE_SIZE */

/** @brief The HT region in RAM; erased flash is 0xFF. */
extern uint8_t fake_flash_memory[FLASH_HT_SIZE];

// Test Statistics and Fault Injection
extern int mock_erase_count;          /**< Page erases performed (one per erase+program). */
extern int mock_program_count;        /**< Programs performed. */
extern int mock_power_cut_after_ops;  /**< -1 = no power cut; N = every operation after the N-th fails. */
extern int mock_op_counter;           /**< Erase and program operations so far. */
extern bool mock_strict_mode;         /**< true = alignment and 0→1 bit-transition errors fail the test. */

/** @brief Erases the region (all 0xFF), zeroes the counters, turns off the power cut and turns on strict mode. */
void fake_flash_reset(void);

/** @brief True once the simulated power cut has happened. */
bool mock_power_dead(void);

#endif

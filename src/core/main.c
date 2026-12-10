/**
 * @file main.c
 * @brief System boot and RTOS initialization.
 * @author Guillermo O'Tuama Pascual
 * @date 2026-01-20
 * @details This is the main module. It performs system initialization and starts the FreeRTOS scheduler. It:
 * - Initializes the HAL library
 * - Enables the flash ECC correction interrupt
 * - Loads the parameter store
 * - Configures the system clock for the Init state, where every boot starts
 * - Initializes board peripherals
 * - Creates the OBC task and starts the FreeRTOS scheduler
 * - With `POCAT_TARGET_TEST` (./build.sh --target-test, bench only, never flight) it starts
 *   the on-target test task instead of the OBC task
 */

#include "main.h"
#include "stm32l4xx_hal.h"
#include <stdio.h>
#include "obc.h"
#include "clock.h"
#include "periph.h"
#include "state_machine.h"
#include "log.h"
#include "time.h"
#include "param_store.h"
#include "flash.h"
#ifdef POCAT_TARGET_TEST
#include "target_test.h"
#endif

/** @brief Handle for the OBC FreeRTOS task*/
static TaskHandle_t obc_task_handle;

TaskHandle_t main_get_obc_handle(void) { return obc_task_handle; }

#ifdef POCAT_TARGET_TEST
/**
 * @brief Slot that holds the OBC handle, for the on-target test image only (never flight).
 * @details The test harness creates a task that plays the OBC task and stores its handle here,
 * so `main_get_obc_handle()` and `obc_is_caller()` see it. Declared in target_test.h.
 * @return Pointer to `obc_task_handle`.
 */
TaskHandle_t *main_tt_obc_handle_slot(void) { return &obc_task_handle; }
#endif

/* Private function prototypes */

/**
 * @brief Main function
 *
 * @details 
 * - Initializes the hardware abstraction layer
 * - Configures the system clock
 * - Initializes peripherals
 * - Creates the OBC task
 * - Starts the FreeRTOS scheduler.
 *
 * @return This function should never return.
 */
int main(void)
{

  HAL_Init();

  /* From here on a corrected flash ECC error is cleared at once: while its flag is set, a double error raises no NMI */
  flash_ecc_init();

  /* Persistent parameters into RAM: reads flash only, before anything else needs them */
  param_store_load();

  ClockFreq_t freq = freq_for_state(OBC_STATE_INIT);
  if (!systemclock_init_for_freq(freq)) {
      Error_Handler();
  }
  periph_init_for_freq(freq);

  log_init();
  time_init();
  printf("\r\n=======================\r\n pocat flight software\r\n=======================\r\n\r\n");
  
#ifdef POCAT_TARGET_TEST
  /* On-target test image (./build.sh --target-test): the test task replaces the OBC task. Never flight. */
  target_test_start();
#else
  BaseType_t result = xTaskCreate(obc_task, "OBC", OBC_STACK_SIZE, NULL, OBC_PRIORITY, &obc_task_handle);

  if (result != pdPASS) {
      printf("Failed to create OBC task!\r\n");
  } else {
      printf("OBC task created successfully\r\n");
  }
#endif

  vTaskStartScheduler();

  return 0;
  
}


/**
  * @brief  This function is executed in case of error occurrence.
  * @todo Implement error handling mechanism.
  */
void Error_Handler(void)
{
  /* USER CODE BEGIN Error_Handler_Debug */
  /* User can add his own implementation to report the HAL error return state */
  __disable_irq();
  while (1)
  {
  }
  /* USER CODE END Error_Handler_Debug */
}
#ifdef USE_FULL_ASSERT
/**
  * @brief  Reports the name of the source file and the source line number
  *         where the assert_param error has occurred.
  * @param  file: pointer to the source file name
  * @param  line: assert_param error line source number
  * @retval None
  */
void assert_failed(uint8_t *file, uint32_t line)
{
  /* USER CODE BEGIN 6 */
  /* User can add his own implementation to report the file name and line number,
     ex: printf("Wrong parameters value: file %s on line %d\r\n", file, line) */
  /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */

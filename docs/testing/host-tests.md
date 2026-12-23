# Host tests: details

Quick start: [test/README.md](../../test/README.md).

## Directory structure
```
test/
  CMakeLists.txt            pocat_add_suite() helper + one line per suite
  framework/unity/          Unity test framework (third party, unchanged)
  mocks/
    stubs_hal/              stm32l4xx_hal.h (handle typedefs, HAL_IWDG_Refresh), empty stm32l476xx.h
    stubs_hal_flash/        stm32l4xx_hal.h for test_flash_driver: the FLASH registers and SYSCFG_MEMRMP as plain memory,
                            with the register bits of the real stm32l476xx.h (generated/flash_reg_bits.h, made by
                            CMakeLists.txt); every write through WRITE_REG(), SET_BIT(), CLEAR_BIT() or MODIFY_REG() goes
                            to the suite's fake flash controller. HAL_FLASH_Unlock(), HAL_FLASH_Lock() and
                            FLASH_PageErase() are only declared: the suite defines them as copies of ST's code
    stubs_rtos/             FreeRTOS.h task.h queue.h semphr.h event_groups.h timers.h (declarations only)
    fake_rtos.c/.h          single-threaded FreeRTOS fake + control/inspection API; counts tick overflows like the kernel;
                            a timer reports its period, whether it runs and its reload mode, and a period of 0 fails
                            configASSERT as in the kernel; a settable scheduler state (running after a reset), so a
                            test can be main() before the scheduler starts
    fake_hal.c/.h           peripheral handle instances (hiwdg, huart4, ...) + IWDG refresh counter
    fake_clock.c/.h         clock_* / periph_* fakes with call counters
    fake_obdh_requests.c/.h obdh_param_write_request() served at once by the real param_store_write(), run as the OBDH task
                            of the suite's task table; call log (ID, length, block time) and a hook run at every request
                            (test_state_machine, test_beacon_period). The flash image and the region and old-map requests
                            went with flash plan step 5a
    fake_flash_driver.c/.h  flash_read/program/erase_page over the data area, with power cuts, ECC errors, doublewords
                            programmed wrong without an ECC error and pages that fail to erase; counts reads and programs
                            (test_param_store, test_state_machine, test_ring, test_ht_store, test_beacon_period)
    stub_task_entries.c/.h  empty payload_task, eps_task, ... so task_management.c links; a settable OBC handle for tm_current_index()
  support/
    pocat_test_main.h       -l / -f handling + POCAT_RUN_TEST macro
    sim_tasks.c/.h          "let every task run its pause protocol once" (block hook)
    map_at.c/.h             RAM mapped at a fixed host address (VirtualAlloc or mmap), for code that uses absolute addresses
  suites/                   one test_<module>.c per module
```

Naming: `fake_*` is a working, simplified implementation with a control/inspection API. `stub_*` does nothing.

## Suites

| Suite | Label | Covers |
|---|---|---|
| `test_notifications` | infra | `wait_for_notification`, notification bit map, self-tests of the fake RTOS |
| `test_task_management` | obc | task table, pause/resume handshake (separate pause and resume acknowledgements), health-driven reset, the index of each OBDH client; only the OBC task creates, pauses, resumes or resets tasks or runs the health check (`obc_is_caller()`) |
| `test_state_machine` | obc | state to frequency; Init: every boot starts in it, the activation flags skip their steps (only a value of 1), the standby lasts 45 minutes and is stored, a reboot with both flags set waits at first contact for `TC_PING`, the PING ends Init in `NOMINAL`, other state requests do not end it, and a lower-power request made during Init follows the PING at once; transitions pause the old and resume the new tasks and store nothing, none for the current state; no clock switch without OBDH's pause acknowledgement, and the retry of the request the state machine keeps; only the OBC task boots, ends Init or changes the state (`obc_is_caller()`). Runs the real parameter store over the fake flash driver |
| `test_comms_frame` | comms | SHA-256/HMAC known answers, air frame encode/decode, dedup ring |
| `test_radio_link` | comms | steps shared by everything that drives the radio (`radio_link.c`) over a scripted interrupt: only the radio interrupt ends a wait, and what else arrives stays pending for the main loop; health reported during long waits; a frame on air not cut by another one to send; an interrupt from before the frame not taken for its TX_DONE; a frame that the radio refuses or never finishes reported; a late ACK or NACK never passed on to COMMS |
| `test_hk_history` | comms | HK history copy for the downlink (`hk_history.c`) over a fake `ht_read_request()`: the format byte, then SEQ, LEN and block per record; oldest first from FROM_SEQ, numbers missing in the store; a copy filled to its last byte and never beyond; the next copy going on from the last SEQ; nothing stored or the first read refused; one block time for all the reads |
| `test_beacon_period` | comms | beacon period (`beacon_period.c`) over the real parameter store: a period outside 10–3,600 s refused with nothing stored, both limits accepted; stored with the caller's block time, and only then the beacon task told; a period the store did not take changes nothing; the same period again applied again; the stored period read back, and the default when it is outside the limits; one repeating timer, started with the stored period at the first apply, also after a reboot, and kept by a restarted beacon task (KI-13); the timer tells the beacon task to transmit |
| `test_param_store` | obdh | parameter store (`param_store.c`): defaults, two copies, compaction, a new half header that reads back wrong (the old half kept), wear, a power cut at every step, reload, a stored record of an ID no longer in the table skipped (as boards that stored `PARAM_OBC_MODE` still hold); callers (FLS-REQ-110): another task's load and write refused with nothing read, programmed or changed, `main()` before the scheduler starts served, a restarted OBDH served |
| `test_ring` | obdh | ring module (`ring.c`) of the HT, payload and OBC-log stores: slot layout, the header check (a header damaged without an ECC error, a zeroed slot), one erase per page per lap, a page that fails to erase or a slot that fails to program skipped, a header, data or trailer that reads back with an ECC error or wrong without one written again on the next page, the wrap of the sequence number, a power cut at every step of an append |
| `test_ht_store` | obdh | telemetry-history store (`ht_store.c`) on the real ring and POCKET+: the 30 s credit (0 at boot, every window bounded across resets, kept by an OBDH restart), blocks byte for byte as POCKET+ makes them, the open block lost at a restart or reset, old-format slots blank, dropped posts counted; another task's load, add and read refused with nothing read, programmed or changed, the credit and the open block included (FLS-REQ-110) |
| `test_obdh_requests` | obdh | OBDH request protocol (`obdh_requests.c` + `obdh.c`), through its two requests since step 5a, the parameter write and the HT block read: one deadline per request, `HAL_BUSY` / `HAL_TIMEOUT`, data by copy (a read carries none: length 0), a block longer than the caller's buffer refused with nothing written, answers by number and client, OBDH paused (it sleeps until the resume) or restarted; posts never answered and never taking the clients' entries (V14) |
| `test_flash_driver` | obdh | the real flash driver (`flash.c`) over a fake flash controller that acts as RM0351 says the chip does and fails the test where the chip would stall or lock up (FLASH_CR written while busy or locked, a wrong key sequence, a cache reset while the cache is on), with RAM mapped at the data area's address (tests that need it are ignored if the host has that address in use). The three HAL functions the driver calls (`HAL_FLASH_Unlock()`, `HAL_FLASH_Lock()`, `FLASH_PageErase()`) are copies of ST's code in the suite, so their writes reach the fake controller. Program and erase step by step against RM0351 §3.3.6–3.3.7 and the HAL: each doubleword first word first, a program that is not whole doublewords refused, a target that is not erased refused before anything is written, all-zero data included (FLS-DRV-120), a doubleword the chip refuses (WRPERR) stopping the program there; the erase's page and bank, also with the banks swapped (`get_bank()`), an error the chip reports returned and cleared, error flags left by an earlier operation cleared first, an erase that cannot unlock FLASH_CR; FLASH_CR locked again, the data cache off while an operation runs, the caches flushed as the HAL does; the erase wait sleeps, the program wait does not. An operation that stays busy returns `HAL_TIMEOUT` at its limit without writing FLASH_CR, and the next one clears what it left (V13 on the driver); one that lasts exactly its limit succeeds. The interface reset after a task deleted during an erase or a refused program, when idle (no key written), and with the flash stuck busy. The ECC correction interrupt (enabled at boot above the kernel's mask, a correction left since reset counted, the address decoded in bank 1, bank 2 and system memory, ECCC cleared and ECCD left to the NMI, interrupts off from the read of FLASH_ECCR to the clear and PRIMASK restored, nothing done without a flag); the clear before each read; a double error in a read reported whether its NMI ran before the check (the count shows it) or has not run yet (ECCD shows it, and the driver leaves it to the NMI), and an earlier one not failing a later read (FLS-INT-040); the NMI counting a double error outside the program image, recording its address and clearing ECCD alone (the suite sets the linker symbols that end the image); an NMI that is not a double error left alone; program and erase leaving the interrupt on; unit data read-only; ranges outside their region refused |
| `test_uptime` | infra | uptime from the tick counter (`uptime.c`), across the 32-bit tick wrap |

## Conventions (R1-R6)

- **R1. Under test means `#include` the `.c`.** Include every production `.c` that is under test or holds static state, so tests can inspect `static` variables. Link stateless helpers through `SOURCES`. Never do both for the same file (duplicate symbols).
- **R2. Reset everything in `setUp()`.** Call `fake_rtos_reset()`, `sim_tasks_reset()` and the module fakes' resets. Also reset the statics of the included modules (task table handles and `paused`, `task_event_group_handle`, the health module statics) and then call `health_init()`. A suite that runs the OBC's functions (state changes, task management, the health check) makes the test task the OBC task with `stub_set_obc_handle(fake_rtos_test_task())`: they do nothing for any other caller.
- **R3. `tearDown()` checks balance.** Assert `fake_rtos_critical_depth() == 0` and `fake_rtos_suspend_all_depth() == 0`.
- **R4. Tests for open bugs.** A test that reproduces a known production bug runs like any other test and keeps its real assertions, so it FAILS until the bug is fixed. Its Doxygen block has `@bug <ID>` with the expected and the actual behaviour, and the bug is listed in `known-issues.md`. It must fail with an assertion, not crash: if the bug is a memory overrun that AddressSanitizer would abort on, make the overrun land in memory the test owns (see the canary in `test_comms_frame`'s KB-1 tests), so the rest of the suite still runs.
- **R5. Documentation and names.** Use the same Doxygen style as `src/`. Test names read as commands: `test_<action>_<expected>`.
  - **File header** (`@file`, `@brief`, `@date`, `@details`):
    - what is under test;
    - how the suite is built (which `.c` files are `#include`d and which are in `SOURCES`);
    - which fakes it uses and how they are set up;
    - how to run it.
  - **Every test** gets a `/** @brief ... @details ... */` block. `@brief` says the expected behaviour in one sentence. `@details` explains the scenario (arrange, act, expected) and *why it matters on the satellite*.
  - **Known-bug tests** add `@bug <ID> (test/README.md)` with the expected and the actual behaviour.
  - **Helpers, `setUp`/`tearDown` and `main`** get a short `@brief` too. `setUp` should say which statics it resets and why.
  - `test/suites/test_task_management.c` is a complete example.
- **R6. `main()` template** (from `support/pocat_test_main.h`):
  ```c
  int main(int argc, char **argv) {
      if (pocat_parse_args(argc, argv) != 0) return 1;
      POCAT_BEGIN();
      POCAT_RUN_TEST(test_x);
      return POCAT_END();
  }
  ```

## The fakes in short

- **Single-threaded.** `xTaskCreate` only records a task; it never runs it. The test decides who is "running" with `fake_rtos_set_current_task()`, and whether the scheduler has started with `fake_rtos_set_scheduler_state()`.
- **Blocking calls.** When a call would block (event-group wait, queue, notification, mutex), the fake first runs the **block hook** (once, never re-entrantly). `sim_tasks_run_pending` is such a hook: every created task with a pending notification runs `tm_check_pause`. If the wait is still unmet the fake advances time by the timeout and returns "timeout". With `portMAX_DELAY` the test **fails with "deadlock"** (or only records it after `fake_rtos_expect_deadlock(true)`).
- **Inspection.** The fakes record notifications (`fake_rtos_notify_log_*`, `fake_rtos_bits_sent_to`), flash calls (`fake_obdh_call_at`), clock switches (`fake_clock_*`); timers answer the kernel's own queries (`xTimerGetPeriod`, `xTimerIsTimerActive`, `uxTimerGetReloadMode`).
- **Fault injection.** `fake_rtos_fail_task_create_at(n)`, `fake_rtos_fail_next_event_group_create()`, `sim_tasks_set_unresponsive(mask)`, `fake_obdh_inject_error(err)`; on the flash driver, `fake_flashdrv_cut_power_after(n)`, `fake_flashdrv_inject_ecc()`, `fake_flashdrv_inject_wrong_program()`, `fake_flashdrv_fail_erase()`.
- `configASSERT` fails the running test with file and line. Like real FreeRTOS, it also fires for `xEventGroupWaitBits` with an empty bit mask, for `xQueueCreate` with length 0, and for `xQueueSend` / `xQueueReceive` with a block time while the scheduler is suspended.
- A notification rejected by `eSetValueWithoutOverwrite` (one is already pending) delivers nothing and is not recorded in the notify log, as in FreeRTOS.
- The comms suite is built against a **test-only PSK** (`00 01 ... 0F`) generated into the build directory. It is not the flight key.

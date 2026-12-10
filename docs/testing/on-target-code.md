# On-target test image: how the code fits together

A guide for reading or changing the code in `src/target_test/` and `include/target_test/`. What the campaign checks and the rules (TS-1..TS-14) are in [on-target.md](on-target.md); how to run it is in [test/README.md](../../test/README.md#on-target-tests-stm32). Every function has its Doxygen block: public ones in the headers, `static` ones in the `.c`.

None of this code is in the flight firmware (see [section 1](#1-how-it-gets-into-the-image-and-stays-out-of-flight)).

---

## 1. How it gets into the image (and stays out of flight)

| Place | What it does |
|---|---|
| `build.sh --target-test` | Configures CMake with `-DPOCAT_TARGET_TEST=ON` in `build_target_test/` (the flight `build/` is untouched). Passes `POCAT_TT_TAG` (default: git short hash, `-dirty` if the tree changed) and `POCAT_TT_SUITES` (default `all`). |
| `CMakeLists.txt` (`if(POCAT_TARGET_TEST)`) | Adds the 7 harness files, plus one `target_test_<suite>.c` per selected suite (`frame_kb1` → `target_test_frame.c`). Defines `TT_SUITE_<NAME>=1` on `target_test_registry.c` for each suite. Adds the `-Wl,--wrap=` options (section 4). An unknown or not yet implemented suite name is a CMake error. |
| `src/core/main.c` | The only production file that knows about it, and only inside `#ifdef POCAT_TARGET_TEST`. It calls `target_test_start()` instead of creating the OBC task, and defines `main_tt_obc_handle_slot()`. |

`src/target_test/` is **outside** the source globs of `CMakeLists.txt`, so only the `if(POCAT_TARGET_TEST)` block can add these files; `target_test.c` also stops with `#error` if `POCAT_TARGET_TEST` is not defined. The flight `.bin` is byte-identical with and without these files.

---

## 2. Call flow, from `main()` to `TT:END`

```
main()                                         src/core/main.c
 ├─ clock, peripherals, log_init(), time_init()   (same as flight, boot clock 2 MHz)
 ├─ target_test_start()                        target_test.c      ← instead of xTaskCreate(obc_task)
 │   ├─ tt_read_reset_cause()                  reads and clears the RCC reset flags
 │   ├─ tt_vcp_init()                          USART2 = ST-LINK virtual COM port, 115200 8N1
 │   ├─ tt_persist_init()                      target_test_persist.c: backup-domain access
 │   ├─ tt_wraps_boot_init()                   target_test_wraps.c: clears spy and simulated faults
 │   ├─ boot decision                          new run, or continue the stored one (below)
 │   ├─ tt_persist_store()                     saves the position and boot count
 │   ├─ case->pre_scheduler(phase)             only for cases that must act before the kernel runs
 │   ├─ tt_tasks_init()                        target_test_tasks.c: job queues + worker task "TTWORK"
 │   └─ xTaskCreate(supervisor_task, "TTSUP", prio 7)
 └─ vTaskStartScheduler()

supervisor_task()                              target_test.c
 ├─ print_begin()                              TT:BEGIN ...
 ├─ if the last boot died inside a case → TT:CASE ... FAIL reason=reset_<cause>
 └─ loop over tt_registry_get(suite)           target_test_registry.c
     ├─ first case of a suite: TT:SUITE BEGIN, tt_erase_regions()    target_test_flash.c
     ├─ run_case()
     │   ├─ TT_CTX_RUNNER → tt_run_in_worker()  case runs in task "TTWORK"
     │   ├─ TT_CTX_OBC    → tt_run_as_obc()     case runs in task "OBC", created on first use (obc_is_caller() is true)
     │   │     └─ case fn(ctx) → tt_check*() / tt_block() / tt_note()   target_test_checks.c
     │   └─ TT:CASE <suite>.<case> PASS|FAIL|BLOCKED ...
     ├─ last case of a suite: end_suite() → erase regions, TT:SUITE END
     ├─ tt_persist_store()
     └─ do_reboot("isolation") if the next suite has boot_per_case, a suite ended, or a case got stuck
         → NVIC_SystemReset() → main() again → target_test_start() continues the run
 then TT:END, and TT:SUMMARY every 5 s until RESET
```

**Boot decision** (`target_test_start()`): it starts a **new run** if the backup registers hold no valid state, the reset came from power-up or the RESET button (`POR/BOR`, `PIN`), the last run had ended (`TT_F_DONE`), or the stored suite no longer exists. Otherwise it **continues**. If the stored flags say a case was in progress (`TT_F_IN_PROGRESS`), that case is reported FAIL with the reset cause, and the unplanned-reset counter goes up.

**Phases:** a case that has to survive a reboot (for example, to check what is left in flash after one) calls `tt_reboot_to_phase(n)`. The board restarts, the same case runs again, and `tt_phase()` returns `n`. Values that must survive go in `tt_scratch_set()` / `tt_scratch_get()` (7 registers, cleared when the case starts at phase 0).

---

## 3. The files

### Headers (`include/target_test/`)

| File | For whom | Contents |
|---|---|---|
| `target_test.h` | `main.c` | `target_test_start()`, `tt_info()`, `tt_kick()`, `tt_now_us()`, `main_tt_obc_handle_slot()`; the output protocol |
| `tt_harness.h` | suite files | The types (`tt_case_t`, `tt_suite_t`, `tt_case_ctx_t`, `tt_result_t`, `tt_ctx_kind_t`, `tt_region_bit_t`), `TT_CASE()`, the checks, waits, scratch registers and phases, `tt_run_as_obc()`, stub control, region erase, spy and simulated faults |
| `tt_internal.h` | harness files only | Console (`tt_line()`), persisted state (`tt_pstate_t`, `tt_persist_*`), registry, `tt_tasks_init()`, `tt_run_in_worker()`, stack minima, `tt_wraps_boot_init()` |

### Harness (`src/target_test/`, always compiled into the test image)

| File | Role | Main functions |
|---|---|---|
| `target_test.c` | Console, boot decision, supervisor, reporting | `target_test_start()`, `supervisor_task()`, `run_case()`, `end_suite()`, `print_begin()`, `do_reboot()`, `tt_reboot_to_phase()`, `tt_line()`, `tt_info()`, `tt_wait_ms()`, `tt_kick()`, `tt_now_us()`, `vApplicationStackOverflowHook()` |
| `target_test_checks.c` | Verdict of a case | `tt_check()`, `tt_check_eq_u32()`, `tt_check_eq_i32()`, `tt_check_mem()`, `tt_check_near_u32()`, `tt_block()`, `tt_note()`. The first failing check is kept as `chk=<name> exp=<v> act=<v>` |
| `target_test_persist.c` | State across reboots in RTC backup registers DR16–DR31 (magic `0x77545431` in DR16) | `tt_persist_init/valid/load/store()`, `tt_pstate_unplanned()`, `tt_scratch_get/set()` |
| `target_test_registry.c` | Ordered list of the suites compiled in | `tt_registry_count()`, `tt_registry_get()`, `tt_registry_names()` |
| `target_test_tasks.c` | The tasks the cases run in, and stub subsystem tasks | `tt_tasks_init()`, `tt_run_in_worker()`, `tt_run_as_obc()`, `tt_stub_*()`, the seven `__wrap_<name>_task()` |
| `target_test_wraps.c` | Wrappers around the flash driver and `xTaskCreate` | `__wrap_flash_program/erase_page/read/interface_reset()`, `__wrap_xTaskCreate()`, `tt_spy_*()`, `tt_sim_*()` |
| `target_test_flash.c` | Erasing a suite's data regions | `tt_erase_regions()`, `tt_region_id()` |

### Suites (`src/target_test/`, one file per suite, compiled only if selected)

| Suite | File | Host twin | Production code it runs |
|---|---|---|---|
| `frame_kb1` | `target_test_frame.c` | KB-1 tests of `test/suites/test_comms_frame.c` | `frame.c`, `auth.c` |
| `notifications` | `target_test_notifications.c` | `test/suites/test_notifications.c` | `notifications.h` bit map, the real FreeRTOS kernel |
| `uptime` | `target_test_uptime.c` | `test/suites/test_uptime.c` | `uptime.c` |
| `comms_frame` | `target_test_comms_frame.c` | `test/suites/test_comms_frame.c` | `frame.c`, `dedup.c`, and a private copy of `auth.c` (`#include`d to reach its static SHA-256) |
| `flash_driver` | `target_test_flash_driver.c` | `test/suites/test_flash_driver.c` | `flash.c` on the real chip |
| `ring` | `target_test_ring.c` | `test/suites/test_ring.c` | `ring.c`, `crc32.c`, `flash.c` |
| `task_management` | `target_test_task_management.c` | `test/suites/test_task_management.c` | `task_management.c`, `health.c`, the real task table |

Each suite file ends with a `tt_case_t` table built with `TT_CASE(...)` and one `const tt_suite_t tt_suite_<name>`.

---

## 4. Linker wrappers (`-Wl,--wrap=`)

With `--wrap=sym`, every call to `sym` from **another object file** goes to `__wrap_sym`, and `__real_sym` is the original. Calls inside the same `.c` are not redirected (no case relies on that).

| Symbol | Wrapper in | What the wrapper does |
|---|---|---|
| `payload_task`, `eps_task`, `comms_task`, `adcs_task`, `transceiver_task`, `beacon_task` | `target_test_tasks.c` | A stub loop: `wait_for_notification()`, the real `tm_check_pause()`, `health_kick()`. It can be made unresponsive, and it records what it received. No radio, no sensors (TS-8). |
| `obdh_task` | `target_test_tasks.c` | The same stub, or the real OBDH task after `tt_stub_use_real_obdh(true)`. |
| `flash_program`, `flash_erase_page`, `flash_read`, `flash_interface_reset` | `target_test_wraps.c` | Calls the real driver. Optional spy (`tt_spy_*`: erase count per page, log of programs) and simulated faults (`tt_sim_*`: a page that fails to erase, a range that reads like an ECC error, a corrupted doubleword, a power cut after n steps). Labelled `inj=spy` / `inj=sim`. |
| `xTaskCreate` | `target_test_wraps.c` | Calls the real one, or fails the n-th call after `tt_sim_fail_task_create_in(n)`. |

---

## 5. Adding things

**A case to an existing suite:**
1. Write `static void case_<name>(tt_case_ctx_t *c)` with its Doxygen block: `@brief` (the expected behaviour) and `@details` with Arrange, Expected (with its source), Host twin, Injection, Known issue (TS-9).
2. Check with `tt_check*()`. Use `tt_block()` only if the precondition could not be set up.
3. Add a row to the suite's table: `TT_CASE("<name>", case_<name>, TT_CTX_RUNNER or TT_CTX_OBC, timeout_ms, "<req>", "<host twin>", "<inj>", "<KB/KI or NULL>")`.

**A new suite:**
1. Create `src/target_test/target_test_<suite>.c` with the file header (context, regions, injections, isolation) and `const tt_suite_t tt_suite_<suite>`.
2. In `CMakeLists.txt`, add the name to `TT_KNOWN_SUITES` and `TT_IMPLEMENTED_SUITES`.
3. In `target_test_registry.c`, add the `extern`, the table entry and the name, each inside `#if TT_SUITE_<SUITE>`.
4. Document it in [on-target.md](on-target.md) (case list, class C cases, discrepancies).

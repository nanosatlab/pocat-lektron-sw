# POCAT Lektron SW - Tests

Two kinds of test, both kept out of the flight firmware:

| | Host tests (this folder) | On-target tests |
|---|---|---|
| Runs on | your PC, in Docker (native gcc + Unity, ASan/UBSan) | the STM32L476 Nucleo board |
| Proves | the logic, including faults that are hard to cause on hardware | the same logic on the real chip: 32-bit, real kernel, real flash, timing, stacks |
| Code | `test/` (built only with `-DBUILD_TESTING=ON`) | `src/target_test/`, `include/target_test/` (built only with `build.sh --target-test`) |
| Details | [docs/testing/host-tests.md](../docs/testing/host-tests.md) | [docs/testing/on-target.md](../docs/testing/on-target.md) |

---

## Host tests

PowerShell, from the repo root, with Docker Desktop running:

```powershell
docker build -t pocat-tests -f Dockerfile.test .        # once, or when Dockerfile.test changes
docker run --rm -v "${PWD}:/app" pocat-tests            # all suites
```

Anything after `pocat-tests` goes to `run_tests.sh`:

| Argument | What it does |
|---|---|
| *(nothing)* | build and run all suites |
| `--list` | list the suites |
| `--label obc` | suites with that label (`obc`, `comms`, `obdh`, `infra`) |
| `state_machine` | suites whose name matches |
| `test_state_machine -l` | list the tests of one suite |
| `test_state_machine -f NOMINAL_to_SURVIVAL` | run only tests whose name contains the text |

Keep the quotes around `${PWD}:/app` (the path has spaces). In Git Bash use `-v "$(pwd -W)":/app` and `MSYS_NO_PATHCONV=1`.

**Add a suite:** write `test/suites/test_<name>.c` (template in `support/pocat_test_main.h`) and add one line to `test/CMakeLists.txt`: `pocat_add_suite(test_<name> LABEL <label> SOURCES ...)`.

**Rules in one line each** (full text: [host-tests.md](../docs/testing/host-tests.md#conventions-r1-r6)):
- R1 `#include` the production `.c` under test, so `static` state is visible.
- R2 `setUp()` resets the fakes and every static of the included modules.
- R3 `tearDown()` checks critical sections and scheduler suspension are balanced.
- R4 a test for an open bug runs like any other and FAILS until the bug is fixed; its `@bug` names the ID in the table below.
- R5 Doxygen on the file, every test (`@brief` + `@details`) and every helper; names read `test_<action>_<expected>`.
- R6 `main()` uses the template.

Never build the default target in `build_test/` (it is the ARM firmware).

---

## On-target tests (STM32)

A separate test image, never flight software. These steps are for Windows (PowerShell, from the repo root); for Linux see [on-target.md](../docs/testing/on-target.md#on-linux).

1. **Build** (all suites, or add `-e POCAT_TT_SUITES=ring,flash_driver`):
   ```powershell
   docker run --rm -v "${PWD}:/app" pocat-build-env bash build.sh --target-test --clean
   ```
2. **Open PuTTY** to see the results: Connection type *Serial*, Serial line `COMx`: the number of the ST-LINK virtual COM port, which changes from PC to PC (Device Manager → Ports (COM & LPT) → "STMicroelectronics STLink Virtual COM Port (COMx)"), Speed `115200`. In *Session → Logging* choose "All session output" to keep a log.
3. **Flash** (drive D: = NOD_L476RG). The board starts the campaign by itself; press the black RESET button if no `TT:BEGIN` line appears.
   ```powershell
   Copy-Item build_target_test\pocat_lektron_sw.bin D:\
   ```
4. Wait for the `TT:END ... result=PASS|FAIL` line, then **restore the flight firmware**:
   ```powershell
   Copy-Item build\pocat_lektron_sw.bin D:\
   ```

- The campaign **erases** the PARAM_A/B, HT, PAYLOAD and OBC_LOG regions of the board.
- Results are PASS, FAIL or BLOCKED only. Expectations come from requirements and header contracts, never from what the code does now; a failing case stays FAIL.
- Keep the logs outside `build_target_test\` (a rebuild can delete them).
- Automated review: instead of PuTTY, `.\tools\tt_capture.ps1 -Port COMx -Csv <file>.csv -Log <file>.log` reads the same port, saves a CSV and exits 0 = PASS, 1 = FAIL, 2 = incomplete, 3 = port error. Only one program can hold the port: close PuTTY first.

Batch 1 (101 cases: frame_kb1, notifications, uptime, comms_frame, flash_driver, ring, task_management) ran on the board on 2026-12-23: 94 pass, 7 fail ([why](../docs/testing/on-target.md#the-7-failures-of-2026-12-23)). Standard TS-1..TS-14, harness, output protocol, per-case lists and evidence: [on-target.md](../docs/testing/on-target.md). How the code fits together (call flow from `target_test_start()`, every file and wrapper, how to add a case): [on-target-code.md](../docs/testing/on-target-code.md).

---

## Known issues

Bugs found by the tests. Production code is not fixed from test work; the full history is in [known-issues.md](../docs/testing/known-issues.md).

| ID | Where | Problem | Status |
|---|---|---|---|
| KB-1 | `comms/frame.c` `decode_raw()` | LEN 243..255 overflowed `AirFrame_t` before authentication | Fixed 2026-11-29 (`6007fca`); board 12/12 PASS |
| KB-2 | `transceiver/transceiver.c` | `ack_buf[8]`, but `air_encode_ack()` writes 16 bytes: stack overflow on every ACK | Fixed 2026-12-23 |
| KB-3 | `obc/state_machine.c` | overlapping state writes in flash | Fixed 2026-11-21 |
| KI-4 | `obc/task_management.c` `tm_check_pause()` | PAUSE + RESUME together left the task paused | Fixed 2026-11-12 |
| KI-5 | `obdh/obdh.c` | paused OBDH busy-looped | Fixed 2026-11-12 |
| KI-6 | `adcs/adcs.c` | private mode bits instead of `N_ADCS_DESIRED_STATE_*`: IDLE starts detumbling | **Open**, no test |
| KI-7 | `utils/RadioLib/radiolib_wrapper_mock.c` | old API, `build.sh --mock` did not build | Fixed 2026-12-23 |
| KI-8 | `comms/tc_handler.c` | TC length not checked before storing | Fixed 2026-11-21 |
| KI-9 | `obc/task_management.c` `tm_create_tasks()` | returns -1, header says `pdFAIL` | **Open**; board case FAILs by design |
| KI-10 | ring (was `ht_handling.c`) | sequence wrap picked the wrong oldest slot | Fixed 2026-11-21 |
| KI-11 | ring (was `ht_handling.c`) | a bad page stopped history storage | Fixed 2026-11-21 |
| KI-12 | `comms/comms.c` | paused COMMS busy-looped | Fixed in the code (`comms.c:62`), no test |
| KI-13 | `comms/beacon.c` | a new timer at every beacon-task restart | Fixed 2026-11-24 |
| KI-27 | `comms/lora_cfg.c` | radio at SF8, config table and timeouts at SF10 | Fixed 2026-12-23: SF8 everywhere |
| KI-28 | `transceiver/transceiver.c`, `comms/saw.c`, `comms/arq.c` | the beacon could cut the frame on air | Fixed 2026-12-23 |
| KI-29 | `comms/saw.c`, `transceiver/transceiver.c` | transceiver restarted while waiting for an ACK, LoRa config lost | Fixed 2026-12-23 |
| KI-30 | `transceiver/transceiver.c` | queues of COMMS read only once: hang at the first telecommand after a boot (seen on the board), commands lost after a COMMS restart | Fixed 2026-12-23 |
| KI-31 | `comms/tc_handler.c` | any frame, even a late ACK, ran as a telecommand | Fixed 2026-12-23 |
| KI-32 | `transceiver/transceiver.c`, `utils/RadioLib/radiolib_wrapper.cpp` | radio not starting: deaf for good, and nothing reset the board | Fixed 2026-12-23: started again every 2 s, watchdog reset after 10 min |
| KI-33 | `transceiver/transceiver.c` | receiver restarted every second, long frames lost | Fixed 2026-12-23 |
| KI-34 | hardware (OBC/COMMS board or ground radio) | the satellite hears the ground station about 35 dB weaker than expected | **Open**: not caused by the firmware |

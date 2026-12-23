# On-target tests (STM32L476 Nucleo)

Detail of the on-target campaign. Quick start: [test/README.md](../../test/README.md#on-target-tests-stm32).

How the code is organised (call flow, files, wrappers, adding a case or suite): [on-target-code.md](on-target-code.md).

The host suites run on a 64-bit PC with sanitizers and fakes. The **on-target campaign** runs the same logic on the real STM32L476 (32-bit layout, arm-none-eabi-gcc `-Og`, FreeRTOS task stacks, the real flash, the real kernel). It is a **separate image, never flight software**: it is built only with `./build.sh --target-test` (CMake option `POCAT_TARGET_TEST`), its code is in `src/target_test/` and `include/target_test/` (outside the source globs), and the flight build contains no symbol from it (the flight `.bin` is byte-identical with and without these files). The only line of production code that knows about it is a `#ifdef POCAT_TARGET_TEST` accessor and one `#ifdef` in `main()`.

The goal of this campaign is to **define standards and report**: expectations come from requirements and contracts, **never from what the current code does**. A case that fails stays FAIL; production code is not changed from test work (TS-14).
## The standard (TS-1 to TS-14)

| ID | Rule |
|---|---|
| TS-1 | **Source of every expectation**, in this order: (1) requirement ID and text (FLS-*, TTC, SPF, O/V/F review items); (2) header contract (`@brief`/`@return`/`@details` in `include/**`); (3) external standard or datasheet (RM0351, DS10198, FIPS 180-4, RFC 4231, FreeRTOS V11.2.0 API); (4) behaviour written in `test/README.md` or these docs; (5) the host test's own `@brief`/`@details`, only for what it states. Never the production code or its current output. Never a host assertion weaker than the contract (KI-9: the host asserts `!= pdPASS`, the header says `pdFAIL`: the board expects `pdFAIL`). When the contract and the host twin disagree, the contract wins and the case is listed under "Discrepancies". When no source exists, the case says `req=UNSPECIFIED` and is listed under "Open questions for spec owners". Expected numbers are computed from named constants or the spec, never captured from a run. |
| TS-2 | **Traceability.** Each case prints `req=` (an ID, `hdr:<file>`, `RM0351:<section>`, `FIPS-180-4:..`, `RFC4231:..`, `README:KI-n`, `hostdoc:<test>` or `UNSPECIFIED`), `twin=` (the host test or `none`), `inj=` (`none`, `stub`, `ctx`, `boot`, `raw`, `spy`, `sim`, `time`, `heap`, `kill`, `tick`) and `kb=` when it is linked to a known bug. The same fields are in the tables below. |
| TS-3 | **Results.** PASS: every check holds. FAIL: a check fails, the case timed out, or the board reset during it (the line shows the first failing check as `chk=<name> exp=<v> act=<v>`). BLOCKED: the harness could not set up the precondition (never used for the behaviour under test). There is no ignored or skipped result. Open known bugs run and report FAIL with `kb=`. The campaign **passes** only with `fail=0`, `blocked=0` and no unplanned reset. |
| TS-4 | **Numbers are explicit.** Every tolerance names its source (1 tick = 1 ms for kernel waits; 2 us for TIM5; datasheet maxima for the flash) and is never widened after seeing a result. |
| TS-5 | **Isolation.** The production modules keep static state, so the board reboots (`NVIC_SystemReset`) before every case. State that must survive lives in the RTC backup registers. A suite may share one boot (`boot_per_case = false`) only when no case keeps state past its end (`frame_kb1`, `comms_frame`, `notifications`, `uptime`). Region contents survive reboots, so a suite's regions are erased before its cases and left erased after, and every case that dirties one erases it again at its start. No case depends on an earlier one. |
| TS-6 | **Determinism.** Fixed patterns, no `rand()`, scripted interleavings. Evidence is two consecutive campaigns that agree; a case that differs between them is "flaky" and counts as FAIL in the docs. |
| TS-7 | **Time limits.** A case's limit is 2 x its specified waits + 5 s (at least 5 s). An overrun is FAIL with `reason=timeout` and a reboot. Loops longer than 1 s refresh the watchdog. A reset during a case is recorded at the next boot as FAIL `reason=reset_<cause>` and the campaign goes on. |
| TS-8 | **Fidelity.** Real modules wherever possible. Injection only where the real thing cannot be arranged, always labelled `inj=`; simulated-fault cases are reported as "behaviour under a simulated fault". COMMS, TRANSCEIVER, BEACON, EPS, ADCS and PAYLOAD are always stubs on the board (no RF, no sensors). |
| TS-9 | **Per-case documentation.** Each case function has `@brief` (the expected behaviour) and `@details` with Arrange, Expected (with its source), Host twin, Injection and Known issue. Each suite file's header states the context, regions, injections and isolation. Class C cases (below) have no code: they are listed with the reason and the weaker equivalent, and the suite prints `TT:INFO <suite> host_only=<n>`. |
| TS-10 | **Naming.** The suite is the host suite name without `test_`; the case is the host test name without `test_`; target-only cases start with `tgt_`. `frame_kb1` keeps its names. |
| TS-11 | **Protocol** (below). |
| TS-12 | **Evidence.** The capture log is `<date>_<tag>_<suites>.log` and a CSV from `tt_capture.ps1 -Csv`; the tag is the git short hash plus `-dirty` if the tree differs. These docs never claim a pass without a log; the evidence table says "not yet run". |
| TS-13 | **Safety.** Only data regions (PAYLOAD, HT, PARAM_A/B, OBC_LOG), only through the driver; never code, the backup image, staging or unit data (read only); no option bytes, no bank swap; nothing that fires deployment hardware. |
| TS-14 | **Production code is never modified for a test.** The only allowed hook is the `#ifdef POCAT_TARGET_TEST` accessor in `main.c`. |

## Classes of case

| Class | Meaning |
|---|---|
| A | The real module on the real board, no injection. |
| B | Needs a harness arrangement: the OBC role task (`ctx`), stub subsystem tasks (`stub`), a raw slot written through the real driver (`raw`), a spy or simulated fault in the driver layer (`spy`, `sim`), heap exhaustion (`heap`), a deleted task (`kill`). |
| C | Not possible on the board without code that does not exist or a hardware event that cannot be produced safely. No code; listed with the reason and the weaker equivalent. |

## Harness design

- **Supervisor** (`target_test.c`, priority 7): decides at boot (before the scheduler) whether to start a new run or continue the stored one, runs the suites in order, erases regions, refreshes the IWDG, prints every result, reboots between cases.
- **Worker** (`TTWORK`, the transceiver task's priority and stack size): runs `TT_CTX_RUNNER` cases. **OBC role** (`OBC`, the OBC task's priority and stack): runs `TT_CTX_OBC` cases; its handle is stored where `main_get_obc_handle()` reads it, so `obc_is_caller()` is true inside it and nowhere else. It does what the first lines of the OBC task do (`obdh_queues_create()`, `health_init()`) and never gives the IWDG to the health monitor.
- **Stub subsystem tasks** (`target_test_tasks.c`): the seven task entries of the task table are replaced at link time (`-Wl,--wrap=<name>_task`). A responsive stub behaves like the top of a real task's loop: `wait_for_notification()`, the real `tm_check_pause()`, `health_kick()`. It can be made unresponsive; it records what it received, how many times it started and what `tm_current_index()` returned inside it.
- **Linker wrappers** (`target_test_wraps.c`): `flash_program`, `flash_erase_page`, `flash_read`, `flash_interface_reset` and `xTaskCreate` pass through to the real function. Optional layers: a **spy** (erase count per page, log of `flash_program` calls) and **simulated faults** (a page whose erase fails, a range that fails to read like an ECC double error, a doubleword programmed with 3 bits wrong, a power cut after n steps, one failing `xTaskCreate`). The linker only redirects references **between object files**: calls inside `flash.c` itself are not wrapped (no case relies on that). The spy and the simulation are cleared at every boot.
- **Persistence** (`target_test_persist.c`): RTC backup registers DR16 magic `0x77545431`, DR17 run id, DR18 position (suite, case, phase), DR19 suite pass/fail, DR20 suite blocked/boot number, DR21-23 run pass/fail/blocked, DR24 flags (case in progress, campaign done, unplanned resets), DR25-31 scratch registers of the running case. `periph_rtc_init()` uses only DR0. A power-up or the RESET button (cause PIN or POR/BOR) starts a new run; a soft reset or a watchdog reset with a valid state continues the run.
- **Regions**: `TT_REGION_*` masks. A suite lists the regions it may erase; the supervisor erases them (only pages that are not already blank) before and after the suite.
- **Resources**: the image uses less RAM than the flight image (the real subsystem tasks are not linked). The worker and the OBC role have the stacks of the tasks they stand for; each `TT:CASE` line prints `heap_min=` (smallest free heap ever, bytes) and `stk_min=` (smallest free stack of the running role, words).

## Build, flash, capture (from the repo root)

### On Windows (PowerShell)

```powershell
# 1. build the campaign image (all implemented suites; or -e POCAT_TT_SUITES=ring,flash_driver)
docker run --rm -v "${PWD}:/app" pocat-build-env bash build.sh --target-test --clean
# 2. flash it: copy the .bin to the Nucleo's drive (NOD_L476RG, drive D: on the bench PC)
Copy-Item build_target_test\pocat_lektron_sw.bin D:\
# 3. capture (COMx = the ST-LINK virtual COM port, see Device Manager → Ports); then press the black RESET button
.\tools\tt_capture.ps1 -Port COMx -Csv build_target_test\run.csv
# 4. restore the flight firmware
docker run --rm -v "${PWD}:/app" pocat-build-env bash build.sh --clean
Copy-Item build\pocat_lektron_sw.bin D:\
```
`build.sh` labels the image with the git short hash (plus `-dirty`) unless `POCAT_TT_TAG` is set; `POCAT_TT_SUITES` selects suites (an unknown or not yet implemented name is a CMake error). `tt_capture.ps1` exits 0 only for `TT:END result=PASS` with no unplanned reset, 1 for FAIL, 2 for an incomplete run (idle timeout 240 s by default, a non-recoverable `TT:FATAL`), 3 if the port cannot be opened; `-ReplayFile <log>` re-evaluates a saved log. A board that was powered before the capture started keeps printing `TT:SUMMARY`; lines before the first `TT:BEGIN` are ignored.

### On Linux

Checked on Arch Linux on 2026-12-23. The steps are the same; [`tools/tt_capture.py`](../../tools/tt_capture.py) replaces the PowerShell script, with the same rules, CSV and exit codes, and needs only Python 3. Start the capture before the board is reset, because it waits for a `TT:BEGIN`:
```bash
# 1. build (or use the Docker command above); POCAT_PSK as for any build
./build.sh --target-test --clean
# 2. capture, in a second terminal; the ST-LINK port is usually /dev/ttyACM0
python3 tools/tt_capture.py --port /dev/ttyACM0 --csv run.csv --log <date>_<tag>_<suites>.log
# 3. flash and reset the board
openocd -f board/st_nucleo_l4.cfg -c "program build_target_test/pocat_lektron_sw.elf verify reset exit"
# 4. restore the flight firmware
openocd -f board/st_nucleo_l4.cfg -c "program build/pocat_lektron_sw.elf verify reset exit"
```
A reset from OpenOCD (`-c "init; reset run; exit"`) drives the reset pin, so it starts a new run like the black button.

Your user needs access to the ST-LINK and to its serial port. If `openocd` says `LIBUSB_ERROR_ACCESS`, or the port cannot be opened, create `/etc/udev/rules.d/70-stlink.rules` with these two lines (your group instead of `<group>`), run `sudo udevadm control --reload` and connect the board again:
```
SUBSYSTEM=="usb", ENV{DEVTYPE}=="usb_device", ATTR{idVendor}=="0483", ATTR{idProduct}=="374b", MODE="0660", GROUP="<group>"
SUBSYSTEM=="tty", ATTRS{idVendor}=="0483", ATTRS{idProduct}=="374b", MODE="0660", GROUP="<group>"
```

### Clock and duration

The 2 MHz boot clock is used throughout, so timings are those of the slowest clock. The independent watchdog (about 32 s) is refreshed by the supervisor. The whole campaign takes 5 min 50 s (measured on 2026-12-23), of which 3 minutes are the time limit of `ring.power_cut_during_an_append_that_erases_without_ecc_error`.

## Output protocol (TS-11; every line ends in `\r\n`)

| Line | Meaning |
|---|---|
| `TT:BEGIN image=target-test tag=<t> run=<id> boot=<n> reset=<cause> sysclk_hz=<n> tick_hz=<n> suites=<list> resume=<suite>.<case>.<phase>\|start` | Start of every boot. |
| `TT:SUITE <s> BEGIN cases=<n> regions=<mask>` / `TT:SUITE <s> END pass=<n> fail=<n> blocked=<n>` | Suite delimiters. |
| `TT:CASE <s>.<c> PASS\|FAIL\|BLOCKED ms=<n> req=<..> twin=<..> inj=<..> [kb=<..>] heap_min=<n> stk_min=<n> [k=v ...] [chk=<name> exp=<v> act=<v>]` | One result. |
| `TT:REBOOT next=<s>.<c>.<phase> reason=isolation\|phase` | Planned reboot; the next `TT:BEGIN` is expected. |
| `TT:INFO` / `TT:WARN` / `TT:FATAL` | Information, warning, unrecoverable problem. |
| `TT:END pass=<n> fail=<n> blocked=<n> unplanned_resets=<n> result=PASS\|FAIL` | End of the campaign. |
| `TT:SUMMARY ...` | The same totals every 5 s after the end. |

## Suites of batch 1

Case names are the host test names without `test_`; `twin` is `test_<case>` unless the table says otherwise. `kb` marks a link to a known bug.

**`frame_kb1`** (12 cases, `target_test_frame.c`, one shared boot): `layout_32bit` (A, hdr:frame.h), `roundtrip_max_payload_242` (A, hdr:frame.h; twin `test_encode_decode_roundtrip`), `encode_rejects_243` (A; twin `test_encode_accepts_242_rejects_243`), `ack_roundtrip` (A, README:KB-2; twin `test_ack_frame_is_16_bytes`), `tampered_242_rejected` (A, hdr:auth.h; twin `test_decode_rejects_tampered_payload`), `reject_len_250_full_frame` (kb=KB-1; twin `test_decode_rejects_len_above_payload_max`), `reject_len_243_full_frame` (kb=KB-1; twin `test_decode_rejects_len_243_without_overflow`), `reject_each_len_243_255` (kb=KB-1; twin `test_decode_rejects_every_len_above_payload_max`), `reject_len_255_in_13_bytes` (kb=KB-1; twin `test_decode_rejects_wrapped_len_in_short_frame`), `reject_len_10_in_12_bytes` (A; twin `test_decode_rejects_len_longer_than_received`), `sweep_auth_len_0_255` (kb=KB-1, no twin), `sweep_len_x_buflen_spec` (kb=KB-1, no twin: all 256 x 256 pairs). On the real board with the fixed `frame.c` the previous image gave `pass=12 fail=0`.

**`notifications`** (8 cases + 3 host-only, one shared boot): A: `wait_returns_zero_when_nothing_pending`, `wait_returns_pending_bits_and_drains_them`, `set_bits_notifications_accumulate` (a helper task is notified twice before it reads; inj=none), `global_pause_resume_bits_do_not_collide_with_task_bits`, `exit_state_group_mask_is_three_bits`, `tm_task_bits_equal_ack_event_bits`; target-only `tgt_kernel_queue_fifo_full` and `tgt_kernel_event_wait_clears` (weaker equivalents of the host fake's self-tests, on the real kernel). C (3): `fake_queue_is_fifo_and_reports_full`, `fake_event_wait_returns_bits_and_clears`, `fake_detects_forever_block` test the host fake RTOS, which does not exist on the board.

**`uptime`** (1 case, one boot): A `uptime_counts_whole_seconds` (the uptime against the tick counter, and the time between two steps against TIM5, tolerance 2,002 us = 2 ticks + 2 us). **Pending (batch 2, own image, not class C):** `uptime_continues_across_the_tick_wrap`, which needs the kernel tick to start near 2^32 (`configINITIAL_TICK_COUNT`, FreeRTOS V11.2.0).

**`comms_frame`** (18 cases + 1 host-only + 5 mapped, one shared boot): A (14): `encode_decode_roundtrip`, `encode_sets_auth_flag_and_total_length`, `decode_rejects_tampered_payload`, `decode_rejects_tampered_header`, `decode_rejects_wrong_version`, `decode_rejects_missing_auth_flag`, `decode_rejects_truncated_frame`, `retx_flag_does_not_change_tag` (hostdoc), `encode_accepts_242_rejects_243`, `ack_frame_is_16_bytes` (kb=KB-2), `nack_frame_carries_reason`, `dedup_finds_added_entry`, `dedup_evicts_oldest_after_16`, `dedup_truncates_ack_to_16_bytes`. B (3, inj=raw: a private copy of `auth.c` with its public functions renamed, to reach the static SHA-256/HMAC): `sha256_abc_known_answer` (FIPS 180-4), `hmac_rfc4231_case2_first8` (RFC 4231), `hmac_two_part_input_equals_single_part`. Target-only `tgt_psk_fingerprint` (reports the first 4 bytes of SHA-256(PSK), never the key; checks the PSK is not blank). C (1): `psk_is_test_key` (the board carries the development or flight key). Mapped to `frame_kb1`: the five KB-1 host tests.

**`flash_driver`** (14 cases + 20 host-only, regions PAYLOAD, one boot per case): A (13): `ecc_init_enables_the_interrupt_above_the_kernel_mask`, `ecc_irq_without_a_correction_changes_nothing`, `ecc_irq_keeps_interrupts_off_when_called_with_them_off` (weaker: no correction can be forced), `ecc_nmi_ignores_an_nmi_without_a_double_error`, `program_writes_each_doubleword_first_word_first` (outcome only), `program_refuses_what_is_not_whole_doublewords`, `program_over_data_is_refused_before_anything_is_written` (FLS-DRV-120), `erase_selects_its_page_in_bank_2_and_erases_only_it` (a priority-1 task advances during the erase: FLS-DRV-100), `erase_leaves_the_ecc_interrupt_on`, `program_leaves_the_ecc_interrupt_on` (after only), `interface_reset_when_idle_flushes_both_caches` (final state), `unit_data_is_read_only`, `a_range_outside_its_region_is_refused` (FLS-DRV-010). B[kill] (1): `interface_reset_after_a_task_deleted_during_an_erase`. The measured erase and program times are printed as `erase_us=` and `program_us=` (DS10198: erase 24.47 ms max, program 90.76 us per doubleword max; `FLASH_ERASE_LIMIT_MS` 100, `FLASH_PROGRAM_LIMIT_MS` 2).

**`ring`** (27 cases + 2 host-only, regions HT and PAYLOAD, one boot per case): A (10): `slot_layout_matches_the_spec`, `blank_region_holds_no_block`, `blocks_read_back_by_sequence_number`, `lengths_from_empty_to_a_full_slot`, `a_block_too_long_for_a_slot_is_refused` (spy), `a_reload_continues_after_the_newest_block`, `slots_of_half_a_page_and_of_a_whole_page` (spy), `a_full_ring_drops_its_oldest_page`, `one_erase_per_page_per_lap` (spy), `the_trailer_is_programmed_last` (spy: order of the real `flash_program` calls instead of a power cut, FLS-INT-010). B[raw] (6): `a_zeroed_slot_counts_as_blank`, `a_length_that_does_not_fit_counts_as_blank`, `sequence_numbers_keep_their_order_across_the_wrap` (kb=KI-10), `a_slot_that_cannot_be_programmed_ends_its_page` (a real stray doubleword), `a_header_damaged_without_an_ecc_error_counts_as_blank` (a header with a wrong check is built, because programmed flash cannot be edited to arbitrary bits), `a_block_cut_short_is_not_read` (F14). B[sim] (11): `a_page_that_fails_to_erase_is_skipped` (kb=KI-11), `two_failing_pages_drop_one_block_after_two_erases` (kb=KI-11), `a_block_that_does_not_read_back_is_written_again`, `a_header_that_does_not_read_back_is_written_again`, `a_trailer_that_does_not_read_back_is_written_again`, `an_ecc_error_in_a_header_hides_only_its_slot`, `a_header_that_reads_back_wrong_is_written_again`, `a_block_that_reads_back_wrong_is_written_again`, `a_trailer_that_reads_back_wrong_is_written_again`, `power_cut_during_an_append_without_ecc_error`, `power_cut_during_an_append_that_erases_without_ecc_error` (a cut inside an erase leaves the page unchanged: a weaker model than a half-erased page). C (2): `power_cut_during_an_append`, `power_cut_during_an_append_that_erases` (the cut doubleword must fail ECC, which needs a real power cut).

**`task_management`** (21 cases, OBC role plus stubs, one boot per case): A (3): `get_task_handle_null_before_creation`, `other_task_cannot_manage_tasks`, `other_task_cannot_run_the_health_check` (weaker: the IWDG refresh count is not readable; the check is that the OBC's own check afterwards still finds the fault). B (14, inj=stub/ctx): `create_tasks_creates_all_seven_named_tasks`, `task_number_equals_table_index`, `health_expected_only_for_running_tasks`, `pause_notifies_only_selected_tasks`, `pause_handshake_marks_paused_and_drops_health_bit`, `resume_handshake_restores_health_bit`, `paused_task_defers_other_notifications`, `unresponsive_task_times_out_and_pause_returns` (the full 10 s measured with TIM5, tolerance 1,002 us), `pause_and_resume_pending_together_leaves_task_running` (kb=KI-4), `resume_ack_does_not_count_as_pause_ack` (10 s), `running_task_acknowledges_resume`, `health_fault_on_obdh_resets_obdh_not_eps`, `reset_task_restarts_only_that_task`, `current_index_identifies_clients`. B[heap] (2): `create_failure_returns_pdFAIL` (**kb=KI-9, FAIL by design**), `create_failure_when_event_group_fails_returns_pdFAIL`. B[sim] (1): `reset_of_a_task_that_failed_to_restart_changes_nothing` (one `xTaskCreate` made to fail by a linker wrapper, because the memory a deleted task frees makes a real re-creation failure impossible to force). B (1): `table_ack_bits_match_tm_bits` (the host test reads the static table; the board pauses and resumes each row alone, which times out if an ACK bit is wrong). The static `paused` flag and the ACK event group are not readable on the board: the paused state is observed through the health monitor's expected bits (the documented effect) and the handshake results; a restarted task is recognised by its stub's start counter, because the heap may hand the same handle address back.

## Class C: host tests with no on-target version

| Suite | Host tests | Reason | Weaker equivalent |
|---|---|---|---|
| notifications | `fake_queue_is_fifo_and_reports_full`, `fake_event_wait_returns_bits_and_clears`, `fake_detects_forever_block` | They test the host fake RTOS. | `tgt_kernel_queue_fifo_full`, `tgt_kernel_event_wait_clears` on the real kernel; none for the forever-block detection. |
| comms_frame | `psk_is_test_key` | The board carries the development or flight PSK. | `tgt_psk_fingerprint`. |
| flash_driver | `ecc_init_counts_a_correction_left_since_reset`, `ecc_init_leaves_a_double_error_to_the_nmi`, `ecc_irq_records_a_bank_1_address`, `ecc_irq_records_a_bank_2_address`, `ecc_irq_records_a_system_memory_address`, `ecc_irq_leaves_a_double_error_flag_to_the_nmi`, `flash_read_clears_a_pending_correction_before_the_copy`, `flash_read_reports_a_double_error_the_nmi_counted_before_the_check`, `flash_read_reports_a_double_error_whose_nmi_has_not_run_yet`, `flash_read_after_an_earlier_double_error_succeeds` | They need a real ECC event (a corrected or double error), which the chip does not produce on demand. | `ecc_*` final-state cases above; counters are visible in `flash_ecc_stats()`. |
| flash_driver | `program_stops_at_a_doubleword_the_chip_refuses`, `program_that_stays_busy_returns_at_its_limit_without_writing_flash_cr`, `erase_that_stays_busy_returns_at_its_limit_without_writing_flash_cr`, `an_operation_that_lasts_exactly_its_limit_succeeds`, `erase_reports_an_error_and_clears_it`, `erase_fails_when_flash_cr_stays_locked`, `interface_reset_after_a_task_deleted_during_a_refused_program`, `interface_reset_with_the_flash_stuck_busy_changes_nothing` | They need the chip to fail, stay busy or stay locked. | Measured erase and program times against the datasheet maxima. |
| flash_driver | `erase_with_the_banks_swapped_selects_bank_1` | Swapping the banks risks the code (TS-13). | none |
| flash_driver | `error_flags_left_by_an_earlier_operation_are_cleared_first` | Provisional: no paragraph of RM0351 §3.3.7 gives a safe sequence that leaves PGSERR or PGAERR set. | none |
| ring | `power_cut_during_an_append`, `power_cut_during_an_append_that_erases` | The cut doubleword must fail ECC when read, which needs a real power cut. | The two `*_without_ecc_error` cases (simulated cut). |

## Discrepancies (contract versus host twin)

| Case | Contract | Host twin | Board |
|---|---|---|---|
| `task_management.create_failure_returns_pdFAIL` | `tm_create_tasks()` returns `pdFAIL` when a task creation fails (task_management.h). | Asserts `!= pdPASS` (KI-9). | Expects `pdFAIL`; the code returns `errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY`, so the case reports **FAIL kb=KI-9** until the code or the header changes. |
| `flash_driver.ecc_init_enables_the_interrupt_above_the_kernel_mask` | The priority is above `configMAX_SYSCALL_INTERRUPT_PRIORITY` (flash.h). | Asserts exactly `configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY - 1` (4). | Checks both (`above_kernel_mask`, `priority`); the second comes from the host doc only. |
| `ring.the_trailer_is_programmed_last` | The trailer is programmed last (ring.h). | Cuts the power after each step. | Checks the order of the real `flash_program` calls (weaker, no power cut). |

## Open questions for spec owners

No requirement text (FLS-*, TTC, SPF) is in this repository. These expectations rest only on header text or on the text of a host test, and should be confirmed or replaced by the requirement:
1. The 10 s pause/resume acknowledgement timeout (`TM_PAUSE_ACK_TIMEOUT_MS`) is not in `task_management.h`; it comes from the test docs and the host test.
2. That a pause removes the task from the health monitor's expected set and a resume restores it (`tm_check_pause()` header says only "ACKs the OBC").
3. That `IS_RETX` is excluded from the frame tag (`hostdoc:test_retx_flag_does_not_change_tag`) and the numbers behind the dedup ring: 16 entries, ACK cut to 16 bytes.
4. That an empty `flash_program` (0 bytes) succeeds (the ring module relies on it).
5. The exact ECC interrupt priority (4) against "above the kernel mask".
6. What a ring `ring_append` must report when the power is cut before the block is stored (host and board both require "not reported as stored if lost").
7. Task names `PAYLOAD`, `EPS`, `COMMS`, `ADCS`, `OBDH`, `TRANSCEIVER`, `BEACON` (they come from the host test).

## Evidence

| Date | Tag | Suites | Totals | Log |
|---|---|---|---|---|
| (earlier image) | local | frame_kb1 | pass=12 fail=0 (reported by the bench operator, log not in the repo) | none |
| 2026-12-23 | d669f04 | frame_kb1, notifications, uptime, comms_frame, flash_driver, ring, task_management (101 cases) | pass=94 fail=7 blocked=0 unplanned_resets=0, result=FAIL. Two consecutive campaigns, the same result in every case | `20261223_d669f04_all_run1.log`, `20261223_d669f04_all_run2.log` (not in the repo) |
| 2026-12-23 | 875c06d-80MHz | the same, at 80 MHz (only for this run, `main()` started at `CLK_FREQ_80MHZ`) | pass=99 fail=2 blocked=0 unplanned_resets=0, result=FAIL. Two consecutive campaigns, the same result in every case | `20261223_875c06d-80MHz_all_run1.log`, `20261223_875c06d-80MHz_all_run2.log` (not in the repo) |

The tags are the commits as they were when the images were built. Later the branch was rewritten, only to change the commit messages: `d669f04` is now `3b1750d`, and `875c06d` is `09d19d3`.

### The 7 failures of 2026-12-23

| Case | Why |
|---|---|
| `frame_kb1.sweep_len_x_buflen_spec` (limit 15 s), `ring.blocks_read_back_by_sequence_number`, `ring.a_reload_continues_after_the_newest_block`, `ring.a_header_damaged_without_an_ecc_error_counts_as_blank` (limit 5 s) | They ran out of time (TS-7): the limits do not count the computing time at 2 MHz. With longer limits they pass, in 17.7 s, 5.8 s, 6.0 s and 5.9 s (log `diag.log`) |
| `ring.power_cut_during_an_append_that_erases_without_ecc_error` (limit 180 s) | It also runs out of time, and not even 15 minutes are enough at 2 MHz. It reads the whole store twice after each of its 7 power cuts, and every `ring_read()` takes about 0.2 s because it checks the header of all 512 slots: some 24 minutes in all. At 80 MHz it passes in 52 s |
| `task_management.create_failure_returns_pdFAIL` | KI-9, by design |
| `task_management.unresponsive_task_times_out_and_pause_returns` | An error in the test: the stub still answered. Fixed after these campaigns. The pause now waits its 10 s, but the case still fails: the call lasts 10.006 s, because `tm_pause_tasks()` prints a warning on the UART before it returns, and the tolerance is 1 ms (TS-4) |

The slow search also shows in flight code: with 100 blocks stored, one telemetry-history download brought 17 blocks at 80 MHz and only 4 at 2 MHz (Init and Survival), where its 1 s limit runs out. All of them were correct.

At 80 MHz, the clock of Nominal, only the two `task_management` cases fail, and a campaign takes about 1 min 50 s. The pause then lasts 10.004 s. So the five time-outs come from the limits at 2 MHz, not from the code under test.

## Over the air (satellite board, 2026-12-23)

The transceiver fixes (KI-27 to KI-33) were also tested on the OBC/COMMS board of the HIL bench, against the lab's ground radio (CubeCell, 868 MHz, SF8, 10 dBm), with an antenna on both. The script played the ground station and signed its frames with the development key.

| | `obdh-compression-wip`, with only KI-30 repaired | `fix/transceiver` |
|---|---|---|
| Telecommands of 154 bytes acknowledged | 22 of 45 | 45 of 45 |
| Telecommands of 15 bytes acknowledged | 42 of 45 | 44 of 45 |
| Late ACK of another frame | runs as `TC_PING` | ignored |
| LoRa change that reverts by itself | no answer on SF8 afterwards | answers |
| Ground silent for 25 s; beacon due during telemetry (3 times) | no failure this time | no failure |
| State changes, telemetry of another satellite, TLE upload, 8 KB download, 77 random telecommands | not run | all pass, 72 of the 77 acknowledged |

Without the repair of KI-30, `obdh-compression-wip` hangs at the first telecommand on this board too. The check in `RadioLib_Init()` that a chip answers works with the real SX1262. The satellite hears the ground station much more weakly than it should: see KI-34.

## KB-1 before/after procedure

To show that `frame_kb1` catches KB-1, build a "before" image from the buggy `frame.c` of the commit before the fix, without touching the working tree. The fix was committed in `6007fca`; the buggy `frame.c` is in its parent `49a1e6e`, so use `49a1e6e` as `<commit-before-the-fix>`:
```powershell
docker run --rm -v "${PWD}:/src:ro" -v "${PWD}/build_target_test_before:/out" -e POCAT_TT_TAG=before-kb1 -e POCAT_TT_SUITES=frame_kb1 pocat-build-env bash -c "set -e; cp -a /src /work; rm -rf /work/build /work/build_test /work/build_target_test /work/build_target_test_before; git -c safe.directory=* -C /src show <commit-before-the-fix>:src/subsystems/comms/frame.c > /work/src/subsystems/comms/frame.c; grep -q AIR_PAYLOAD_MAX_AUTH /work/src/subsystems/comms/frame.c; cd /work; bash build.sh --target-test --clean; cp build_target_test/pocat_lektron_sw.elf build_target_test/pocat_lektron_sw.bin /out/"
```
The same suite on a PC with the buggy `frame.c` gives `pass=6 fail=6`: cases 6, 7, 8, 9, 11 and 12 FAIL (canary_damage=8, 1, bad=13, canary_damage=13, bad=13, violations=1291), cases 1-5 and 10 PASS.

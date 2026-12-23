# <sup>po</sup>CAT Lektron — Flight Software

Flight software for the <sup>po</sup>CAT PocketQube, developed at the Nano-Satellite and Payload
Laboratory ([NanoSat Lab](https://nanosatlab.upc.edu/en)), Universitat Politècnica de Catalunya —
UPC BarcelonaTech, as part of the IEEE Open PocketQube Kit.

The application is a FreeRTOS-based system running on an **STM32L476RG** (Cortex-M4F, up to
80 MHz, 1 MB flash / 128 KB SRAM), built with CMake and the GNU Arm toolchain. Each satellite
subsystem — OBC, OBDH, COMMS, transceiver, beacon, EPS, ADCS and payload — runs as an independent
RTOS task, coordinated by the OBC task through task notifications, event groups and queues.

Extended project documentation lives in the
[NanoSat Lab wiki](https://wiki.nanosatlab.space/shelves/ieee-open-pocketqube-kit).

---

## Table of contents

1. [Status](#status)
2. [Hardware](#hardware)
3. [Software architecture](#software-architecture)
   - [Boot sequence](#boot-sequence)
   - [Task table](#task-table)
   - [OBC state machine](#obc-state-machine)
   - [Task management and health monitoring](#task-management-and-health-monitoring)
   - [Inter-task communication](#inter-task-communication)
   - [COMMS](#comms)
   - [Non-volatile memory map](#non-volatile-memory-map)
4. [Repository layout](#repository-layout)
5. [Getting started](#getting-started)
   - [Toolchain](#toolchain)
   - [Clone, build and flash](#clone-build-and-flash)
   - [Git workflow](#git-workflow)
6. [Debugging tips](#debugging-tips)
7. [Coding conventions](#coding-conventions)
8. [License](#license)

---

## Status

This repository holds code that is either validated or actively under development. Maturity varies a
lot between subsystems:

| Task          | Status                                                                                  |
|---------------|-----------------------------------------------------------------------------------------|
| `OBC`         | Working: boot, state machine, task management, health monitoring, clock switching.      |
| `OBDH`        | Working: serialises all flash access through a request queue; telemetry history partly implemented. |
| `COMMS`       | Working: TT&C v2 telecommand processing, telemetry building, ARQ downlink.              |
| `TRANSCEIVER` | Working: interrupt-driven SX1262 driver task (RadioLib), link-layer ACK / stop-and-wait.|
| `BEACON`      | Working: periodic beacon every 30 s (`BEACON_PERIOD_MS`), period configurable by TC.    |
| `EPS`         | Skeleton: notification handling only; battery gauge (DS2782) reads and heater control are TODO. |
| `ADCS`        | Skeleton: IDLE / DETUMBLING / NADIR states exist, control laws are TODO.                |
| `PAYLOAD`     | Skeleton: activate/deactivate notifications only.                                       |

Code from the previous STM32CubeIDE-based version that has not been ported yet (SGP4/IGRF ADCS
algorithms, VGA camera driver, RFI payload, old COMMS and OBC) is kept under `reference/` for
consultation. It is **not** compiled.

## Hardware

| Item            | Value                                                                       |
|-----------------|-----------------------------------------------------------------------------|
| MCU             | STM32L476RGT, LQFP64 (Cortex-M4F, 1 MB flash, 128 KB SRAM)                  |
| Clock           | 80 MHz (HSI 16 MHz + PLL) in nominal; 8 MHz / 2 MHz (MSI) in low-power states; LSI for RTC and IWDG |
| HAL             | STM32Cube HAL for STM32L4xx (`external/STM32L4xx_HAL_Driver`)                |
| RTOS            | FreeRTOS (CMSIS-RTOS v2 wrapper), `heap_4`, 48 KB heap, 1 kHz tick          |
| Radio           | Semtech SX1262 via [RadioLib](https://github.com/jgromes/RadioLib) on `SPI2` (PB13–PB15), NSS PB12, BUSY PA8, DIO1 PA10, RESET PC9 |
| Debug console   | `UART4` (PC10 TX / PC11 RX), 115200 8N1                                     |
| Timers          | SysTick (HAL + FreeRTOS tick), `TIM5` (µs timing), `TIM2` (RadioLib tone, probably unused) |
| Other           | `IWDG` hardware watchdog, `RTC` (Unix time), `ADC1` (internal temperature)  |
| Debug probe     | SWD on PA13/PA14 (ST-Link V2)                                               |

Peripheral initialisation is hand-written in `src/utils/periph.c` (no `.ioc` / CubeMX
regeneration). Peripherals whose timing depends on the system clock (SPI2, ADC1, TIM5) are
reconfigured by `periph_reconfigure_for_freq()` when the OBC changes the clock.

## Software architecture

### Boot sequence

`main()` (`src/core/main.c`):

1. `HAL_Init()`.
2. Reads the last OBC state from flash (`CURRENT_STATE_ADDR`); falls back to `BOOT` if invalid.
3. Configures the system clock for that state (`freq_for_state()`) and initialises peripherals.
4. Initialises the debug log and the RTC time module, prints the boot banner.
5. Creates **only the OBC task** and starts the scheduler.

The OBC task then creates the OBDH request queue, sets up health monitoring and the IWDG, and creates
every subsystem task — running or paused depending on the boot state (`state_machine_boot()`).

### Task table

Stack sizes (in words) and priorities are defined in `include/subsystems/obc/obc.h`. Higher number =
higher priority.

| Task          | Priority | Stack | Entry point                                         |
|---------------|----------|-------|-----------------------------------------------------|
| `OBC`         | 6        | 1024  | `obc_task` (`src/subsystems/obc/obc.c`)              |
| `OBDH`        | 5        | 1024  | `obdh_task` (`src/subsystems/obdh/obdh.c`)           |
| `COMMS`       | 4        | 1024  | `comms_task` (`src/subsystems/comms/comms.c`)        |
| `TRANSCEIVER` | 4        | 1024  | `transceiver_task` (`src/subsystems/transceiver/transceiver.c`) |
| `BEACON`      | 4        | 512   | `beacon_task` (`src/subsystems/comms/beacon.c`)      |
| `EPS`         | 3        | 512   | `eps_task` (`src/subsystems/eps/eps.c`)              |
| `ADCS`        | 2        | 1024  | `adcs_task` (`src/subsystems/adcs/adcs.c`)           |
| `PAYLOAD`     | 1        | 512   | `payload_task` (`src/subsystems/payloads/payload.c`) |

Subsystem tasks are registered in the table in `src/subsystems/obc/task_management.c`; the
`TM_TASK_*` bits in `task_management.h` must stay in the same order.

### OBC state machine

States are defined in `include/subsystems/obc/state_machine.h` and handled in
`src/subsystems/obc/state_machine.c`:

| State       | Clock  | Running tasks                                                    |
|-------------|--------|------------------------------------------------------------------|
| `BOOT`      | 80 MHz | All                                                              |
| `NM` (nominal)      | 80 MHz | All                                                      |
| `CM` (contingency)  | 80 MHz | All except `PAYLOAD`                                     |
| `SSM` (sun-safe)    | 8 MHz  | `EPS`, `COMMS`, `OBDH`, `TRANSCEIVER`, `BEACON`          |
| `SM` (survival)     | 2 MHz  | `EPS`, `COMMS`, `OBDH`, `TRANSCEIVER`                    |
| `SAFE_HOLD` | 80 MHz | All (placeholder)                                                |

Transitions are requested by sending the OBC task an `N_OBC_EXIT_STATE_TO_*` notification.
`change_state()` then saves the previous state, pauses the old state's tasks, switches the clock and
reconfigures peripherals if needed, resumes the new state's tasks, and persists the new state to
flash so it survives a reset.

### Task management and health monitoring

- **Pause / resume.** Tasks are never suspended from outside. The OBC sends `N_TASK_PAUSE` /
  `N_TASK_RESUME` and waits (up to 10 s) for each task to ACK through an event group. Every
  subsystem task calls `tm_check_pause()` at the top of its loop; notifications received while
  paused are deferred and processed after resuming.
- **Software watchdog.** Each running task calls `health_kick(HEALTH_BIT_*)` periodically. The OBC
  calls `health_check()` every loop; if a task missed its kick within the 5 s period it is deleted
  and recreated (`tm_handle_health_faults()`). The hardware `IWDG` is refreshed only when a full
  period passes with no faults. Paused tasks are excluded from the check.

### Inter-task communication

- **Task notifications** (`include/utils/notifications.h`). Index 0 carries per-task command bits
  named `N_<TARGET>_<ACTION>` (bits are reused independently per target task), plus the global
  `N_TASK_PAUSE` / `N_TASK_RESUME`. Index 1 (`OBDH_NOTIFY_IDX`) is reserved for flash-operation
  completion. Tasks read index 0 with `wait_for_notification()`.
- **Event groups** (`include/utils/events.h`, `health.h`) — pause/resume ACK bits and health kicks.
- **Queues**:
  - `obdh_queue_handle` — flash read/write requests. **OBDH is the only task that touches flash at
    runtime.** Other tasks call `OBDH_Read_Request()` / `OBDH_Write_Request()`
    (`include/utils/flash.h`), which block until OBDH replies with the HAL status.
  - `rx_queue` / `tx_queue` — air frames between `TRANSCEIVER` (link layer, only task that talks to
    RadioLib) and `COMMS` (application layer).

### COMMS

The link uses LoRa through RadioLib. The default configuration (`src/subsystems/comms/lora_cfg.c`)
is 868 MHz, SF10, 125 kHz, CR 4/5, 18 dBm; it can be changed at runtime by telecommand with a
staged commit and automatic revert if no valid frame is received afterwards.

Frames follow the TT&C v2 protocol (`include/subsystems/comms/types.h`):

- `frame.c` — frame encoding/decoding; `auth.c` — HMAC-SHA256 tag (truncated to 8 bytes) using the
  pre-shared key from `psk.h` (generated by `build.sh`, see [Set the pre-shared key](#1-set-the-pre-shared-key)).
- `tc_handler.c` — telecommand dispatch; `tm_builder.c` — telemetry frames; `beacon.c` — beacon.
- `saw.c` — stop-and-wait link-layer ACKs; `arq.c` — ARQ sessions for bulk up/downlink;
  `dedup.c` — duplicate-frame filtering; `cad.c` — channel activity detection; `timing.c` —
  time-on-air based timeouts.

Build with `./build.sh --mock` to replace the radio with a mock that prints TX frames and never
receives (`src/utils/RadioLib/radiolib_wrapper_mock.c`).

### Non-volatile memory map

Data is stored in the MCU's internal flash. Addresses live in `include/utils/flash.h`; application
data starts at `0x0803_0000`, above the code region:

| Region                  | Base address  | Contents                                          |
|-------------------------|---------------|---------------------------------------------------|
| State machine           | `0x0803_0000` | Current/previous OBC state, deployment flags      |
| Time                    | `0x0803_0008` | Ground-set time and RTC-derived Unix time         |
| Configuration           | `0x0803_0010` | ADCS gain, gyro resolution, photo and RFI config  |
| TLE                     | `0x0803_0020` | Two 69-character TLE lines (138 bytes)            |
| Calibration             | `0x0803_00AB` | Magnetometer matrix/offset, gyro polynomial, photodiodes |
| Telemetry               | `0x0803_0100` | Temperatures, battery, gyro, magnetometer, photodiodes |
| COMMS counters          | `0x0803_0200` | Packet/window/retransmission counters, timeout, boot time |
| EPS thresholds          | `0x0803_0800` | Nominal / contingency / sunsafe / survival levels |
| RFI config              | `0x0803_1000` | RFI sweep parameters                              |
| Photo buffer            | `0x0804_0000` | Captured image                                    |
| Telemetry history       | `0x080F_EFFF` | Ring of ~89 historical telemetry records          |

Writes go through `Write_Flash()`, which does read-modify-erase-write on every 2 KB page touched,
so even a 1-byte write erases a page. Keep writes infrequent.

## Repository layout

```
├── CMakeLists.txt        # Build definition
├── build.sh              # Generate psk.h + configure + build  (see Getting started)
├── flash.sh              # ELF → BIN + st-flash
├── cmake/
│   ├── toolchain.cmake   #   arm-none-eabi toolchain file
│   ├── startup_stm32l476rgtx.s
│   └── STM32L476RGTX_FLASH.ld / _RAM.ld   # linker scripts
├── include/              # Headers, mirroring src/
│   ├── core/             #   main.h, FreeRTOSConfig.h, stm32l4xx_hal_conf.h, IT handlers
│   ├── subsystems/       #   one folder per subsystem
│   └── utils/            #   shared helpers (flash, notifications, events, health, ...)
├── src/
│   ├── core/             # main.c, interrupt handlers, HAL MSP, syscalls, system init
│   ├── subsystems/
│   │   ├── obc/          #   OBC task, state machine, task management
│   │   ├── obdh/         #   flash gatekeeper, telemetry history
│   │   ├── comms/        #   TT&C v2 protocol, telecommands, beacon, ARQ
│   │   ├── transceiver/  #   radio link-layer task
│   │   ├── eps/  adcs/  payloads/
│   └── utils/            # clock switching, peripherals, flash, health, RTC time, log, RadioLib glue
├── external/             # Third-party, compiled as-is: STM32 HAL, CMSIS, FreeRTOS, RadioLib
├── reference/            # Legacy code from the CubeIDE version, NOT compiled
└── docs/Doxyfile         # Doxygen configuration
```

Each subsystem has `src/subsystems/<name>/<name>.c` with its task entry point and
`include/subsystems/<name>/<name>.h`. CMake globs `src/core/*.c`, `src/utils/*.c` and
`src/subsystems/*/*.c`, so new files in those folders are picked up automatically — re-run
`./build.sh --clean` after adding one so CMake re-globs.

Generate the API documentation with `doxygen docs/Doxyfile` (output in `docs/html/`, git-ignored).

The `build/` folder appears after the first build and is git-ignored — do not commit it.

## Getting started

### Toolchain

The project is built with CMake and the GNU Arm toolchain, and flashed with the open-source
[stlink](https://github.com/stlink-org/stlink) tools. No IDE is required.

| Tool | Package (Debian/Ubuntu) | Package (Arch) |
|------|-------------------------|----------------|
| GNU Arm Embedded Toolchain (`arm-none-eabi-gcc`, `-g++`, `-objcopy`, `-size`) | `gcc-arm-none-eabi libnewlib-arm-none-eabi libstdc++-arm-none-eabi-newlib` | `arm-none-eabi-gcc arm-none-eabi-newlib` |
| CMake ≥ 3.16 and Make | `cmake make` | `cmake make` |
| stlink tools (`st-flash`, `st-info`, `st-util`) | `stlink-tools` | `stlink` |
| GDB for Arm (optional, debugging) | `gdb-multiarch` | `arm-none-eabi-gdb` |
| Git | `git` | `git` |
| ST-Link V2 programmer | — | Ask a contributor for one |

Check that everything is on your `PATH`:

```bash
arm-none-eabi-gcc --version
cmake --version
st-flash --version
```

On Linux, `st-flash` needs permission to access the USB programmer. The distro packages install the
udev rules; if you still get a permission error, unplug and replug the ST-Link, or run
`sudo udevadm control --reload-rules && sudo udevadm trigger`.

### Clone, build and flash

Clone over SSH ([key setup instructions](https://docs.github.com/en/authentication/connecting-to-github-with-ssh)):

```bash
git clone git@github.com:nanosatlab/pocat-lektron-sw.git
cd pocat-lektron-sw
```

#### 1. Set the pre-shared key

The build generates `include/subsystems/comms/psk.h` from `psk.h.in` using the 16-byte link PSK in
the `POCAT_PSK` environment variable (32 hex characters). `psk.h` is git-ignored, so the key never
reaches the repository. Ask a contributor for the key used by the ground station.

```bash
export POCAT_PSK=00112233445566778899aabbccddeeff   # example value, use the real key
```

Add the `export` to your shell profile, or prefix each build with it, so you don't have to retype it.

#### 2. Build

```bash
./build.sh
```

This configures CMake in `build/` and compiles with `make -j4`. The output is
`build/pocat_lektron_sw.elf`; the linker prints flash/RAM usage at the end.

| Flag | Effect |
|------|--------|
| `--clean` | Delete `build/` first and do a full rebuild. Use it after changing CMake options or pulling large changes. |
| `--mock` | Build with the mock radio (`RADIO_MOCK`): no SX1262 needed, TX packets are printed and RX always times out. |
| `--test-instr` | Enable bench-test timing instrumentation (`POCAT_TEST_INSTRUMENTATION`). Off for normal builds. |

Flags can be combined, e.g. `./build.sh --clean --mock`. CMake options are cached in `build/`, so
switching `--mock` on or off should be done together with `--clean`.

#### 3. Connect the programmer

Wire the ST-Link V2 to the SWD header: **SWDIO → PA13**, **SWCLK → PA14**, **GND → GND** (and
3.3 V reference if your ST-Link needs it). Power the board, then check the probe sees the MCU:

```bash
st-info --probe
```

It should report an STM32L4x6 device with 1 MiB of flash. If it reports no programmers or an
unknown chip, check the wiring and power before going further.

#### 4. Flash

```bash
./flash.sh
```

The script converts the ELF to `build/pocat_lektron_sw.bin` with `arm-none-eabi-objcopy` and writes
it to flash at `0x08000000` with `st-flash`. The MCU resets and starts running when it finishes.

The equivalent manual commands are:

```bash
arm-none-eabi-objcopy -O binary build/pocat_lektron_sw.elf build/pocat_lektron_sw.bin
st-flash --reset write build/pocat_lektron_sw.bin 0x08000000
```

Useful extras:

```bash
st-flash erase        # mass-erase the whole flash, including the non-volatile data region at 0x0803_0000
st-flash reset        # reset the MCU without reflashing
```

> `st-flash write` only erases the pages it writes, so persisted data above the firmware image
> (state, configuration, telemetry, see [Non-volatile memory map](#non-volatile-memory-map)) survives
> a reflash. Run `st-flash erase` first if you need a clean slate.

#### 5. See the output

`printf` is redirected to **UART4** (PC10 TX / PC11 RX) at **115200 8N1** (`src/utils/log.c`).
Connect a USB-UART adapter to those pins and open it with any serial terminal, for example:

```bash
picocom -b 115200 /dev/ttyUSB0
# or: screen /dev/ttyUSB0 115200
```

#### Debugging with GDB (optional)

`st-util` exposes the ST-Link as a GDB server on port 4242. The default build type is `Debug`
(`-Og -g3`), so the ELF already has full debug info.

```bash
st-util                                   # terminal 1: start the GDB server
arm-none-eabi-gdb build/pocat_lektron_sw.elf   # terminal 2 (or gdb-multiarch)
(gdb) target extended-remote :4242
(gdb) load                                # flash the ELF
(gdb) break main
(gdb) continue
```

### Git workflow

Branch from `main` — either from the GitHub web UI or locally:

```bash
git branch -a                   # list local and remote branches
git switch <branch-name>        # move to an existing branch
git switch -c <branch-name>     # create a new one

git status                      # review what changed
git add --all
git commit -m "your message"
git push
```

Open a pull request against `main` when the branch is ready for review.

## Debugging tips

### `printf` output

`printf` is already retargeted to `UART4` at 115200 8N1 by `_write()` in `src/utils/log.c`, guarded
by a mutex once the scheduler is running. Just call `printf(...)` and open the serial port (see
[See the output](#5-see-the-output)). Use `\r\n` line endings so serial terminals display lines
correctly.

### Printing floats

The project links against newlib-nano (`--specs=nano.specs`), whose `printf` omits float
formatting: `%f` prints nothing. Either print scaled integers:

```c
printf("Temperature: %d.%02d\r\n", (int)t, (int)(t * 100) % 100);
```

or enable float support by adding `-u _printf_float` to `target_link_options` in
`CMakeLists.txt`. Be aware this pulls in several kB of extra code and uses more stack in the calling
task.

### Stepping through code

See [Debugging with GDB](#debugging-with-gdb-optional). `st-util` is not FreeRTOS-aware, so
`info threads` shows a single thread; use `print pxCurrentTCB->pcTaskName` to see which task is
running. `load` reflashes without leaving GDB.

### Common problems

| Symptom | Likely cause |
|---------|--------------|
| `build.sh` stops with `POCAT_PSK is not set` | Export the key, see [Set the pre-shared key](#1-set-the-pre-shared-key). |
| Frames rejected by the ground station | Satellite and ground station built with different PSKs. |
| Board resets every few seconds | A task stopped calling `health_kick()` (blocked or stuck), so the IWDG is not refreshed. Check the UART log for `task reset due to health check`. |
| `tm: PAUSE ACK timeout` in the log | A task's loop is not calling `tm_check_pause()` or is blocked longer than 10 s. |
| Odd behaviour after reflashing | Persisted state in flash from a previous run (e.g. boot state). Run `st-flash erase` and flash again. |

## Coding conventions

The project follows the [GNU C coding standards](https://www.gnu.org/prep/standards/html_node/Writing-C.html).
In practice:

- Document every public function in its header with Doxygen (`@brief`, `@param`, `@return`).
- Notification bits: `N_<TARGET>_<ACTION>` in `notifications.h`.
- Every subsystem task loop must call `tm_check_pause()` and `health_kick()`.
- Never call `Write_Flash()` / `Read_Flash()` from a task: use `OBDH_Write_Request()` /
  `OBDH_Read_Request()`.

## License

This project was developed at the Nano-Satellite and Payload Laboratory (NanoSat Lab), Universitat
Politècnica de Catalunya — UPC BarcelonaTech.

Released under the **GNU GPL v3**.

Third-party components keep their own licenses: the STM32 HAL, CMSIS and CubeMX-generated code are
BSD-3-Clause / Apache-2.0 (STMicroelectronics, see `external/STM32L4xx_HAL_Driver/LICENSE.txt` and
`external/CMSIS/LICENSE.txt`), FreeRTOS is MIT (`external/FreeRTOS/Source/LICENSE`), and
[RadioLib](https://github.com/jgromes/RadioLib) is MIT.

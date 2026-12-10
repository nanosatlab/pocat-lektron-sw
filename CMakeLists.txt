cmake_minimum_required(VERSION 3.16)

# Load toolchain only if we are not building native tests
if(NOT BUILD_TESTING)
    set(CMAKE_TOOLCHAIN_FILE ${CMAKE_CURRENT_SOURCE_DIR}/cmake/toolchain.cmake)
endif()

project(pocat_lektron_sw)
set(PROJECT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/Src)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(MAIN_SOURCE_FILE main.c)

set(MCU_FAMILY STM32L4xx)   # MCU Family
set(MCU_MODEL STM32L476xx)  # MCU Model

set(CPU_PARAMETERS
    -mcpu=cortex-m4
    -mthumb
    -mfpu=fpv4-sp-d16
    -mfloat-abi=hard)

set(STARTUP_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/cmake/startup_stm32l476rgtx.s)
set(MCU_LINKER_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/cmake/STM32L476RGTX_FLASH.ld)

set(EXECUTABLE ${CMAKE_PROJECT_NAME}.elf)
enable_language(C ASM CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_CXX_STANDARD 20) 

# Include folders

set(CUBEMX_INCLUDE_DIRECTORIES 
    ${CMAKE_CURRENT_SOURCE_DIR}/external/${MCU_FAMILY}_HAL_Driver/Inc
    ${CMAKE_CURRENT_SOURCE_DIR}/external/${MCU_FAMILY}_HAL_Driver/Inc/Legacy
    ${CMAKE_CURRENT_SOURCE_DIR}/external/CMSIS/Device/ST/${MCU_FAMILY}/Include
    ${CMAKE_CURRENT_SOURCE_DIR}/external/CMSIS/Include
)

set(PROJECT_INCLUDE_DIRECTORIES
    ${CMAKE_CURRENT_SOURCE_DIR}/include/core
    ${CMAKE_CURRENT_SOURCE_DIR}/include/utils
    ${CMAKE_CURRENT_SOURCE_DIR}/include/utils/RadioLib
    ${CMAKE_CURRENT_SOURCE_DIR}/include/subsystems/adcs
    ${CMAKE_CURRENT_SOURCE_DIR}/include/subsystems/comms
    ${CMAKE_CURRENT_SOURCE_DIR}/include/subsystems/eps
    ${CMAKE_CURRENT_SOURCE_DIR}/include/subsystems/obc
    ${CMAKE_CURRENT_SOURCE_DIR}/include/subsystems/obdh
    ${CMAKE_CURRENT_SOURCE_DIR}/include/subsystems/payloads
    ${CMAKE_CURRENT_SOURCE_DIR}/include/subsystems/transceiver
)

# Pick exactly one heap + one port to compile; the rest of the FreeRTOS tree can
# stay on disk untouched and simply won't be added to the build.
set(FREERTOS_HEAP "heap_4"       CACHE STRING "FreeRTOS heap_x to compile (heap_1..heap_5)")
set(FREERTOS_PORT "GCC/ARM_CM4F" CACHE STRING "FreeRTOS portable layer to compile")

set(FREERTOS_INCLUDE_DIRECTORIES
    ${CMAKE_CURRENT_SOURCE_DIR}/external/FreeRTOS/Source/include
    ${CMAKE_CURRENT_SOURCE_DIR}/external/FreeRTOS/Source/CMSIS_RTOS_V2
    ${CMAKE_CURRENT_SOURCE_DIR}/external/CMSIS/RTOS2/Include
    ${CMAKE_CURRENT_SOURCE_DIR}/external/FreeRTOS/Source/portable/${FREERTOS_PORT}
)

set(RADIOLIB_INCLUDE_DIRECTORIES
    ${CMAKE_CURRENT_SOURCE_DIR}/external/RadioLib/src
)
	
# Gather sources #MIRAR
file(GLOB_RECURSE STM32CUBEMX_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/external/*.c // 
)
# FreeRTOS is added explicitly below (selectable heap/port), so drop it from the broad
# sweep; otherwise every port.c and every heap_x.c under external/ would get compiled.
list(FILTER STM32CUBEMX_SOURCES EXCLUDE REGEX "external/FreeRTOS/")

file(GLOB_RECURSE PROJECT_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/*.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/utils/*.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/utils/RadioLib/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/subsystems/*/*.c
)

# FreeRTOS: core kernel (non-recursive) + exactly one port + one heap + the wrapper.
file(GLOB FREERTOS_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/external/FreeRTOS/Source/*.c
)
list(APPEND FREERTOS_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/external/FreeRTOS/Source/portable/${FREERTOS_PORT}/port.c
    ${CMAKE_CURRENT_SOURCE_DIR}/external/FreeRTOS/Source/portable/MemMang/${FREERTOS_HEAP}.c
)
list(APPEND FREERTOS_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/external/FreeRTOS/Source/CMSIS_RTOS_V2/cmsis_os2.c
)

# --- RadioLib sources ---
file(GLOB_RECURSE RADIOLIB_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/external/RadioLib/src/*.cpp
)

# Executable files
add_executable(${EXECUTABLE}
    ${STM32CUBEMX_SOURCES}
    ${FREERTOS_SOURCES}
    ${PROJECT_SOURCES}
    ${RADIOLIB_SOURCES}
    ${STARTUP_SCRIPT}
)


# Mock radio option (no hardware required: prints config and TX packets, RX always times out)
option(RADIO_MOCK "Use mock radio implementation" OFF)

# Test instrumentation option (bench test campaign only, see ir-report/test-campaign.md):
# prints TIM5-based microsecond timing for auth tag compute and CAD scan duration over USART2.
option(POCAT_TEST_INSTRUMENTATION "Enable bench test campaign timing instrumentation" OFF)

# On-target self-test image (NOT flight software, see test/README.md "On-target tests"):
# main() starts a test task instead of the OBC task and prints TT: result lines.
option(POCAT_TARGET_TEST "On-target test image (NOT flight): runs the suites in POCAT_TT_SUITES on the board, TT: lines on UART4 + USART2/ST-LINK VCP" OFF)
set(POCAT_TT_TAG "local" CACHE STRING "Label printed in TT:BEGIN to tell images apart")

# Embedded macros(defines)
target_compile_definitions(${EXECUTABLE} PRIVATE
    ${MCU_MODEL}
    USE_HAL_DRIVER
    $<$<BOOL:${RADIO_MOCK}>:RADIO_MOCK>
    $<$<BOOL:${POCAT_TEST_INSTRUMENTATION}>:POCAT_TEST_INSTRUMENTATION>
    $<$<BOOL:${POCAT_TARGET_TEST}>:POCAT_TARGET_TEST>
)

# Add header directories (AFTER add_executable !!)
target_include_directories(${EXECUTABLE} PRIVATE
    ${CUBEMX_INCLUDE_DIRECTORIES}
    ${FREERTOS_INCLUDE_DIRECTORIES}
    ${PROJECT_INCLUDE_DIRECTORIES}
    ${RADIOLIB_INCLUDE_DIRECTORIES}
)

# Target-test sources: src/target_test/ is deliberately OUTSIDE the source globs above,
# so the flight image can never pick it up; it is added only when the option is ON.
if(POCAT_TARGET_TEST)
    # Suites of the campaign. Known = planned names; implemented = those with a source file today.
    set(POCAT_TT_SUITES "all" CACHE STRING "Suites in the target-test image: 'all' or a comma list (frame_kb1,notifications,...)")
    set(POCAT_TT_TICK_START "" CACHE STRING "Reserved (batch 2): initial kernel tick for the uptime_wrap image")
    set(TT_KNOWN_SUITES frame_kb1 notifications uptime uptime_wrap comms_frame flash_driver ring param_store
        ht_store obdh_requests hk_history beacon_period task_management state_machine state_machine_long)
    set(TT_IMPLEMENTED_SUITES frame_kb1 notifications uptime comms_frame flash_driver ring task_management)

    if(POCAT_TT_SUITES STREQUAL "all")
        set(TT_SELECTED ${TT_IMPLEMENTED_SUITES})
    else()
        string(REPLACE "," ";" TT_SELECTED "${POCAT_TT_SUITES}")
    endif()
    foreach(s ${TT_SELECTED})
        if(NOT s IN_LIST TT_KNOWN_SUITES)
            message(FATAL_ERROR "POCAT_TT_SUITES: unknown suite '${s}'. Known: ${TT_KNOWN_SUITES}")
        endif()
        if(NOT s IN_LIST TT_IMPLEMENTED_SUITES)
            message(FATAL_ERROR "POCAT_TT_SUITES: suite '${s}' is not implemented yet. Implemented: ${TT_IMPLEMENTED_SUITES}")
        endif()
    endforeach()
    if(NOT POCAT_TT_TICK_START STREQUAL "")
        message(FATAL_ERROR "POCAT_TT_TICK_START is reserved for the uptime_wrap image (batch 2), not implemented yet")
    endif()

    target_sources(${EXECUTABLE} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/target_test/target_test.c
        ${CMAKE_CURRENT_SOURCE_DIR}/src/target_test/target_test_checks.c
        ${CMAKE_CURRENT_SOURCE_DIR}/src/target_test/target_test_registry.c
        ${CMAKE_CURRENT_SOURCE_DIR}/src/target_test/target_test_persist.c
        ${CMAKE_CURRENT_SOURCE_DIR}/src/target_test/target_test_tasks.c
        ${CMAKE_CURRENT_SOURCE_DIR}/src/target_test/target_test_wraps.c
        ${CMAKE_CURRENT_SOURCE_DIR}/src/target_test/target_test_flash.c
    )
    foreach(s ${TT_SELECTED})
        if(s STREQUAL "frame_kb1")
            set(TT_SRC ${CMAKE_CURRENT_SOURCE_DIR}/src/target_test/target_test_frame.c)
        else()
            set(TT_SRC ${CMAKE_CURRENT_SOURCE_DIR}/src/target_test/target_test_${s}.c)
        endif()
        string(TOUPPER ${s} TT_UPPER)
        target_sources(${EXECUTABLE} PRIVATE ${TT_SRC})
        # Only the registry needs to know which suites exist: changing the list recompiles one file, not the firmware.
        set_property(SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/src/target_test/target_test_registry.c APPEND PROPERTY COMPILE_DEFINITIONS TT_SUITE_${TT_UPPER}=1)
    endforeach()
    # Linker wrappers: the seven task entries of the task table (stubs) and the flash driver (spy / simulated faults).
    foreach(sym payload_task eps_task comms_task adcs_task obdh_task transceiver_task beacon_task
                flash_program flash_erase_page flash_read flash_interface_reset xTaskCreate)
        target_link_options(${EXECUTABLE} PRIVATE -Wl,--wrap=${sym})
    endforeach()
    message(STATUS "Target-test image: suites = ${TT_SELECTED}")
    target_include_directories(${EXECUTABLE} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include/target_test
    )
    # The label is read by target_test.c only (so a new label does not recompile the firmware).
    set_property(SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/src/target_test/target_test.c APPEND PROPERTY COMPILE_DEFINITIONS "POCAT_TT_TAG=\"${POCAT_TT_TAG}\"")
endif()

# Ensure Debug build type is set
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

# Compiler options
target_compile_options(${EXECUTABLE} PRIVATE
    ${CPU_PARAMETERS}
    -Wall
    -Wextra
    -Wpedantic
    -Wno-unused-parameter
    $<$<CONFIG:Debug>:-Og -g3 -ggdb>	# Ensure proper debugger flags
    $<$<CONFIG:Release>:-O2 -g0>	# Optimize in release mode
)


# Ensure debugging symbols in the final executable
target_link_options(${EXECUTABLE} PRIVATE
    -T${MCU_LINKER_SCRIPT}
    ${CPU_PARAMETERS}
    -Wl,-Map=${CMAKE_PROJECT_NAME}.map
    --specs=nosys.specs
    -Wl,--start-group
    -lc
    -lm
    -Wl,--end-group
    -Wl,--print-memory-usage
    -g3 -ggdb  # Ensures GDB debugging info
)

add_custom_command(TARGET ${EXECUTABLE} POST_BUILD
    COMMAND ${CMAKE_SIZE} $<TARGET_FILE:${EXECUTABLE}>
)


# --- Native Testing Infrastructure ---
option(BUILD_TESTING "Build unit tests (requires native compiler)" OFF)
if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(test)
endif()

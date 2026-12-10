/**
 * @file target_test_registry.c
 * @brief Ordered table of the suites compiled into the on-target test image (NOT flight software).
 *
 * @details
 * CMake defines `TT_SUITE_<NAME>=1` for each suite selected with `POCAT_TT_SUITES` and adds its
 * source file, so only the selected suites exist in the image. Later batches add a line here and
 * a name in CMakeLists.txt; nothing else changes.
 */

#include "tt_internal.h"

#if TT_SUITE_FRAME_KB1
extern const tt_suite_t tt_suite_frame_kb1;
#endif
#if TT_SUITE_NOTIFICATIONS
extern const tt_suite_t tt_suite_notifications;
#endif
#if TT_SUITE_UPTIME
extern const tt_suite_t tt_suite_uptime;
#endif
#if TT_SUITE_COMMS_FRAME
extern const tt_suite_t tt_suite_comms_frame;
#endif
#if TT_SUITE_FLASH_DRIVER
extern const tt_suite_t tt_suite_flash_driver;
#endif
#if TT_SUITE_RING
extern const tt_suite_t tt_suite_ring;
#endif
#if TT_SUITE_TASK_MANAGEMENT
extern const tt_suite_t tt_suite_task_management;
#endif

/** @brief The suites of this image, in run order. */
static const tt_suite_t *const s_suites[] = {
#if TT_SUITE_FRAME_KB1
    &tt_suite_frame_kb1,
#endif
#if TT_SUITE_NOTIFICATIONS
    &tt_suite_notifications,
#endif
#if TT_SUITE_UPTIME
    &tt_suite_uptime,
#endif
#if TT_SUITE_COMMS_FRAME
    &tt_suite_comms_frame,
#endif
#if TT_SUITE_FLASH_DRIVER
    &tt_suite_flash_driver,
#endif
#if TT_SUITE_RING
    &tt_suite_ring,
#endif
#if TT_SUITE_TASK_MANAGEMENT
    &tt_suite_task_management,
#endif
    0
};

unsigned tt_registry_count(void)
{
    return (unsigned)(sizeof(s_suites) / sizeof(s_suites[0])) - 1u;
}

const tt_suite_t *tt_registry_get(unsigned i)
{
    return (i < tt_registry_count()) ? s_suites[i] : 0;
}

const char *tt_registry_names(void)
{
    return ""
#if TT_SUITE_FRAME_KB1
        "frame_kb1,"
#endif
#if TT_SUITE_NOTIFICATIONS
        "notifications,"
#endif
#if TT_SUITE_UPTIME
        "uptime,"
#endif
#if TT_SUITE_COMMS_FRAME
        "comms_frame,"
#endif
#if TT_SUITE_FLASH_DRIVER
        "flash_driver,"
#endif
#if TT_SUITE_RING
        "ring,"
#endif
#if TT_SUITE_TASK_MANAGEMENT
        "task_management,"
#endif
        ;
}
